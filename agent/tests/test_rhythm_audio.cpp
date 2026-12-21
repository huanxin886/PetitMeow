#include <algorithm>
#include <cmath>
#include <cstdint>
#include <cstdio>
#include <filesystem>
#include <iostream>
#include <string>
#include <vector>

#include "petit/resource_resolver.hpp"
#include "petit/rhythm_audio.hpp"
#include "petit/tasks_v2.hpp"

namespace {

int g_fail = 0;

#define CHECK(cond)                                                                         \
    do {                                                                                    \
        if (!(cond)) {                                                                      \
            std::cerr << "[FAIL] " << __FILE__ << ":" << __LINE__ << " : " #cond << "\n";  \
            ++g_fail;                                                                       \
        }                                                                                   \
    } while (0)

std::filesystem::path find_repo_resource_root() {
    namespace fs = std::filesystem;
    std::vector<fs::path> candidates = {
        fs::current_path() / "resource" / "resource",
        fs::current_path() / ".." / "resource" / "resource",
        fs::current_path() / ".." / ".." / "resource" / "resource",
        fs::path("D:/Work/PetitMeow-Next/resource/resource"),
    };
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

    // 合成 6 秒 48 kHz 音频：t=1.00s 放 whoosh，t=1.60s 放 W，t=2.20s 放 A，t=2.80s 放 D。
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
        // A 模板前导偏移 -136.3ms
        if (n.key == petit::RhythmPose::A && std::abs(n.t_s - exp_a) < 0.03) found_a = true;
        if (n.key == petit::RhythmPose::D && std::abs(n.t_s - exp_d) < 0.03) found_d = true;
    }
    CHECK(found_w);
    CHECK(found_a);
    CHECK(found_d);

    // 验证 KeyEvidence 确实在对应时间点记录了高分（超过各自原始接收阈值）。
    CHECK(det.evidence().score(1, exp_w, 0.03) >= petit::kRhythmRawAcceptW);
    CHECK(det.evidence().score(0, exp_a, 0.03) >= petit::kRhythmRawAcceptA);
    CHECK(det.evidence().score(2, exp_d, 0.03) >= petit::kRhythmRawAcceptD);
}

void test_key_assignment_and_chart_tracker(const std::filesystem::path& res_root) {
    // 测试 assign_chart_keys：pattern = "XYX"
    std::vector<std::array<double, 3>> scores = {
        {0.92, 0.10, 0.12},  // X -> A (0)
        {0.15, 0.88, 0.10},  // Y -> W (1)
        {0.85, 0.12, 0.14},  // X -> A (0)
    };
    auto ka = petit::assign_chart_keys(scores, "XYX");
    CHECK(ka.cls_to_key['X'] == 0);
    CHECK(ka.cls_to_key['Y'] == 1);
    CHECK(ka.lead > 0.5);

    // 加载真实谱面库，模拟第 1 张谱面的前 4 轮，验证 ChartTracker 锁定与 song_end()。
    auto lib_res = petit::RhythmChartLibrary::load_file(res_root / "audio" / "rhythm" / "charts.json");
    CHECK(lib_res.ok());
    const auto& lib = lib_res.value;
    const auto& target = lib.charts.front();

    petit::RhythmChartTracker tracker(lib);
    const double t0 = 10.0;
    CHECK(tracker.know({target.number}, /*from_start=*/true));
    tracker.begin(t0, /*play=*/false, /*approximate=*/false);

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
        // Push final_until past listen_t + bar_s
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

void test_song_card_matching(const std::filesystem::path& res_root) {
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
}

void test_hub_runtime_and_silent_fallback(const std::filesystem::path& res_root) {
    petit::RhythmAudioHub hub;
    hub.set_consumer_enabled(false);
    hub.set_stream_active(true, 1.0);
    std::vector<std::int16_t> zeros(petit::kRhythmHop, 0);
    hub.feed_pcm16(zeros.data(), zeros.size(), petit::kRhythmSampleRate, 1.02);
    // consumer 关闭时零缓冲开销
    CHECK(hub.latest_position() == 0);

    hub.set_consumer_enabled(true);
    // 喂入 2.5 秒全静音（125 块 @ 20ms）
    for (int i = 0; i < 125; ++i) {
        const double t = 1.0 + static_cast<double>(i + 1) * 0.02;
        hub.feed_pcm16(zeros.data(), zeros.size(), petit::kRhythmSampleRate, t);
    }
    CHECK(!hub.has_audible_recent_audio(3.5));

    petit::RhythmAudioRuntime rt;
    auto ir = rt.init_from_dir(res_root / "audio" / "rhythm", &hub);
    CHECK(ir.ok());
    CHECK(rt.available());
    // 静音游戏应返回 false 并给出静音提示，触发视觉回退
    CHECK(!rt.begin_session(3.5, 3.5, petit::RhythmBanner::Listen));
    CHECK(!rt.error().empty());

    // 喂入非静音信号后 begin_session 应成功
    std::vector<std::int16_t> tone(petit::kRhythmHop, 4000);
    for (int i = 0; i < 10; ++i) {
        const double t = 3.5 + static_cast<double>(i + 1) * 0.02;
        hub.feed_pcm16(tone.data(), tone.size(), petit::kRhythmSampleRate, t);
    }
    CHECK(hub.has_audible_recent_audio(3.7));
    CHECK(rt.begin_session(3.7, 3.7, petit::RhythmBanner::Listen));
    rt.end_session();
}

void test_countdown_and_bar_sanitize_and_config() {
    // 3-2-1 蜂鸣间距 0.50s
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

    auto ecfg = petit::ExplorationAssistConfig::from_json(R"({"enable_rhythm":true,"enable_rhythm_audio":false})");
    CHECK(ecfg.enable_rhythm);
    CHECK(!ecfg.enable_rhythm_audio);

    auto rcfg = petit::AutoRhythmConfig::from_json(R"({"max_songs":3,"replay_bias_ms":-20,"enable_rhythm_audio":false})");
    CHECK(rcfg.max_songs == 3);
    CHECK(rcfg.replay_bias_ms == -20);
    CHECK(!rcfg.enable_rhythm_audio);
}

void test_pr1237_vision_chart_and_whoosh_timing(const std::filesystem::path& res_root) {
    auto lib_res = petit::RhythmChartLibrary::load_file(res_root / "audio" / "rhythm" / "charts.json");
    CHECK(lib_res.ok());
    if (!lib_res.ok() || lib_res.value.charts.empty()) return;
    const auto& lib = lib_res.value;

    // 1. 截屏延迟补偿常量与 listen_parse_window
    CHECK(std::abs(petit::RhythmDetector::kVisionCaptureLagS - 0.07) < 1e-9);
    const auto [ws, we] = petit::RhythmDetector::listen_parse_window(10.0, 12.0);
    CHECK(std::abs(ws - 10.10) < 1e-6);
    CHECK(std::abs(we - 11.95) < 1e-6);

    // 2. 视觉谱面对齐（#1237）：给定曲目卡，输入第 1 轮解析姿态，输出对齐网格的音符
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

    // 构造第 1 轮匹配谱面槽位的视觉解析姿态（附带 POSE 滞后）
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

    // 3. 音频晚起 whoosh 校时（#1237）：横幅晚到 +0.27s，2 个真实 whoosh 一致后校正网格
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

}  // namespace

int main() {
    const auto res_root = find_repo_resource_root();
    CHECK(!res_root.empty());
    if (!res_root.empty()) {
        test_real_assets_and_charts(res_root);
        test_detector_embedded_templates(res_root);
        test_key_assignment_and_chart_tracker(res_root);
        test_song_card_matching(res_root);
        test_hub_runtime_and_silent_fallback(res_root);
        test_pr1237_vision_chart_and_whoosh_timing(res_root);
    }
    test_block_correlator_matches_direct();
    test_countdown_and_bar_sanitize_and_config();

    if (g_fail == 0) {
        std::cout << "[PASS] test_rhythm_audio all checks passed.\n";
        return 0;
    }
    std::cerr << "[FAIL] test_rhythm_audio failed with " << g_fail << " error(s).\n";
    return 1;
}
