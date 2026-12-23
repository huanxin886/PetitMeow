#include <cmath>
#include <iostream>
#include <string>
#include <vector>

#include "petit/coord_mapper.hpp"
#include "petit/rhythm_sign.hpp"
#include "petit/tasks_v2.hpp"

namespace {

int g_failed = 0;

void check(bool cond, const char* expr, int line) {
    if (!cond) {
        std::cerr << "FAIL line " << line << ": " << expr << "\n";
        ++g_failed;
    }
}

#define EXPECT_TRUE(x) check(static_cast<bool>(x), #x, __LINE__)

petit::OcrHit make_ocr(std::string text, int cx, int cy, int w = 60, int h = 24) {
    petit::OcrHit b;
    b.text = std::move(text);
    b.box = petit::Rect{cx - w / 2, cy - h / 2, w, h};
    b.score = 0.99;
    return b;
}

petit::Image make_textured_patch(int w, int h) {
    petit::Image img(w, h, 3);
    for (int y = 0; y < h; ++y) {
        auto* row = img.row(y);
        for (int x = 0; x < w; ++x) {
            row[x * 3 + 0] = static_cast<std::uint8_t>((x * 13 + y * 7) % 256);
            row[x * 3 + 1] = static_cast<std::uint8_t>(((x ^ y) * 19 + 40) % 256);
            row[x * 3 + 2] = static_cast<std::uint8_t>((x * 5 + y * 23 + 110) % 256);
        }
    }
    return img;
}

void test_config_validation() {
    std::string err;
    auto def_cfg = petit::RhythmChallengeConfig::from_json("", &err);
    EXPECT_TRUE(err.empty());
    EXPECT_TRUE(def_cfg.rounds == 2);
    EXPECT_TRUE(def_cfg.interval_s == 60);

    auto ok_cfg = petit::RhythmChallengeConfig::from_json(R"({"rounds":"12","interval":"45"})", &err);
    EXPECT_TRUE(err.empty());
    EXPECT_TRUE(ok_cfg.rounds == 12);
    EXPECT_TRUE(ok_cfg.interval_s == 45);

    err.clear();
    (void)petit::RhythmChallengeConfig::from_json(R"({"rounds":"0"})", &err);
    EXPECT_TRUE(!err.empty());

    err.clear();
    (void)petit::RhythmChallengeConfig::from_json(R"({"interval":"10000"})", &err);
    EXPECT_TRUE(!err.empty());

    err.clear();
    (void)petit::RhythmChallengeConfig::from_json(R"({"rounds":"abc"})", &err);
    EXPECT_TRUE(!err.empty());

    // L3 节奏音频开关配置解析（Wave P1 交接验证）
    const auto assist_def = petit::ExplorationAssistConfig::from_json("");
    EXPECT_TRUE(assist_def.enable_rhythm_audio);
    const auto assist_off = petit::ExplorationAssistConfig::from_json(R"({"enable_rhythm_audio":false})");
    EXPECT_TRUE(!assist_off.enable_rhythm_audio);
    const auto rhythm_def = petit::AutoRhythmConfig::from_json("");
    EXPECT_TRUE(rhythm_def.enable_rhythm_audio);
    const auto rhythm_off = petit::AutoRhythmConfig::from_json(R"({"enable_rhythm_audio":false})");
    EXPECT_TRUE(!rhythm_off.enable_rhythm_audio);
}

void test_screen_state_detection() {
    petit::CoordMapper mapper(1280, 720);
    std::vector<petit::OcrHit> hits = {
        make_ocr("匹配中 3/4", 130, 36),
        make_ocr("是否提前开始", 960, 180),
        make_ocr("本场奖励", 650, 410),
        make_ocr("总成绩 9999", 450, 320),
    };
    petit::RhythmChallengeScreen screen(mapper, hits);
    EXPECT_TRUE(screen.seats().has_value() && *screen.seats() == 3);
    EXPECT_TRUE(screen.queue_badge() != nullptr);
    EXPECT_TRUE(screen.queued());
    EXPECT_TRUE(screen.early_vote() != nullptr);
    EXPECT_TRUE(screen.result());

    // 缺少“总成绩/本场排名”时不得判定为完整结算页。
    petit::RhythmChallengeScreen partial(mapper, {make_ocr("本场奖励", 650, 410)});
    EXPECT_TRUE(!partial.result());
}

void test_yellow_selected_gate() {
    petit::Image yellow_img(100, 40, 3);
    for (int y = 0; y < yellow_img.height(); ++y) {
        auto* row = yellow_img.row(y);
        for (int x = 0; x < yellow_img.width(); ++x) {
            row[x * 3 + 0] = 0;
            row[x * 3 + 1] = 220;
            row[x * 3 + 2] = 240;
        }
    }
    EXPECT_TRUE(petit::is_rhythm_yellow_selected(yellow_img.view(), petit::Rect{0, 0, 100, 40}));

    petit::Image gray_img(100, 40, 3);
    for (int y = 0; y < gray_img.height(); ++y) {
        auto* row = gray_img.row(y);
        for (int x = 0; x < gray_img.width(); ++x) {
            row[x * 3 + 0] = 200;
            row[x * 3 + 1] = 200;
            row[x * 3 + 2] = 200;
        }
    }
    EXPECT_TRUE(!petit::is_rhythm_yellow_selected(gray_img.view(), petit::Rect{0, 0, 100, 40}));
}

void test_sign_search_scan_center_and_recovery() {
    petit::RhythmSignSearch search;
    petit::Image blank(640, 360, 3);
    const auto scan_move = search.next_move(blank.view());
    EXPECT_TRUE(scan_move.dx == 360);
    EXPECT_TRUE(scan_move.forward == 0.0);

    petit::Image tpl = make_textured_patch(40, 60);
    search.add_template(tpl);
    petit::Image centered_scene(640, 360, 3);
    for (int y = 0; y < tpl.height(); ++y) {
        const auto* srow = tpl.row(y);
        auto* drow = centered_scene.row(150 + y);
        for (int x = 0; x < tpl.width(); ++x) {
            drow[(300 + x) * 3 + 0] = srow[x * 3 + 0];
            drow[(300 + x) * 3 + 1] = srow[x * 3 + 1];
            drow[(300 + x) * 3 + 2] = srow[x * 3 + 2];
        }
    }
    const auto fwd_move = search.next_move(centered_scene.view());
    EXPECT_TRUE(fwd_move.dx == 0);
    EXPECT_TRUE(std::abs(fwd_move.forward - 1.0) < 1e-6);

    search.reset();
    petit::Image right_scene(640, 360, 3);
    for (int y = 0; y < tpl.height(); ++y) {
        const auto* srow = tpl.row(y);
        auto* drow = right_scene.row(150 + y);
        for (int x = 0; x < tpl.width(); ++x) {
            drow[(460 + x) * 3 + 0] = srow[x * 3 + 0];
            drow[(460 + x) * 3 + 1] = srow[x * 3 + 1];
            drow[(460 + x) * 3 + 2] = srow[x * 3 + 2];
        }
    }
    const auto turn_move = search.next_move(right_scene.view());
    EXPECT_TRUE(turn_move.forward == 0.0);
    EXPECT_TRUE(turn_move.dx == 300);

    const auto r1 = search.next_move(blank.view());
    const auto r2 = search.next_move(blank.view());
    const auto r3 = search.next_move(blank.view());
    const auto r4 = search.next_move(blank.view());
    EXPECT_TRUE(r1.dx == -100);
    EXPECT_TRUE(r2.dx == 200);
    EXPECT_TRUE(r3.dx == -100);
    EXPECT_TRUE(r4.dx == 360);
}

} // namespace

int main() {
    test_config_validation();
    test_screen_state_detection();
    test_yellow_selected_gate();
    test_sign_search_scan_center_and_recovery();
    if (g_failed == 0) {
        std::cout << "test_rhythm_challenge: ALL PASSED\n";
        return 0;
    }
    std::cerr << "test_rhythm_challenge: " << g_failed << " FAILED\n";
    return 1;
}
