#include "test_framework.hpp"

#include <cmath>
#include <filesystem>
#include <iostream>
#include <numbers>
#include <string>
#include <utility>
#include <vector>

#include "../src/tasks/woodcutting/chop_tile_ai.hpp"
#include "petit/coord_mapper.hpp"
#include "petit/image.hpp"
#include "petit/resource_resolver.hpp"

namespace {

void fill_rect_gray(petit::Image& img, int x0, int y0, int w, int h, std::uint8_t val = 255) {
    for (int y = std::max(0, y0); y < std::min(img.height(), y0 + h); ++y) {
        std::uint8_t* row = img.row(y);
        for (int x = std::max(0, x0); x < std::min(img.width(), x0 + w); ++x) {
            row[x] = val;
        }
    }
}

std::filesystem::path find_repo_resource_root() {
    std::filesystem::path cur = std::filesystem::current_path();
    for (int depth = 0; depth < 6; ++depth) {
        const auto cand = cur / "resource" / "resource";
        if (std::filesystem::exists(cand / "model" / "tree" / "chop_tile_seg_int8.onnx")) {
            return cand;
        }
        if (!cur.has_parent_path() || cur.parent_path() == cur) break;
        cur = cur.parent_path();
    }
    return {};
}

} // namespace

PETIT_TEST(ChopTilePostprocessLogitsAndHudPlayerMasking) {
    using namespace petit;
    constexpr int gw = 48;
    constexpr int gh = 28;
    const std::size_t hw = static_cast<std::size_t>(gw) * static_cast<std::size_t>(gh);
    std::vector<float> logits(3u * hw, 0.0f);
    // 默认背景占优
    for (std::size_t i = 0; i < hw; ++i) {
        logits[0u * hw + i] = 3.0f;
        logits[1u * hw + i] = -2.0f;
        logits[2u * hw + i] = -2.0f;
    }
    // 1) 左上 HUD 内放置假阳性 chop_tile -> 必须被 HUD 掩膜清除
    for (int y = 0; y < 4; ++y) {
        for (int x = 0; x < 6; ++x) {
            const std::size_t idx = static_cast<std::size_t>(y) * gw + x;
            logits[0u * hw + idx] = -2.0f;
            logits[1u * hw + idx] = 4.0f;
        }
    }
    // 2) 中心路侧有效区域放置真实 chop_tile（x=[16..20], y=[13..17]）与 tilled_soil（x=[22..26], y=[13..17]）
    for (int y = 13; y <= 17; ++y) {
        for (int x = 16; x <= 20; ++x) {
            const std::size_t idx = static_cast<std::size_t>(y) * gw + x;
            logits[0u * hw + idx] = -2.0f;
            logits[1u * hw + idx] = 4.0f;
        }
        for (int x = 22; x <= 26; ++x) {
            const std::size_t idx = static_cast<std::size_t>(y) * gw + x;
            logits[0u * hw + idx] = -2.0f;
            logits[2u * hw + idx] = 4.0f;
        }
    }

    auto res = ChopTileSegmenterAI::postprocess_logits(
        logits.data(), gw, gh, 1280, 720, 0.50, 0.45, /*mask_hud_and_player=*/true, nullptr);
    EXPECT_TRUE(res.has_value());
    EXPECT_TRUE(res->from_onnx);
    EXPECT_EQ(res->tile_mask.width(), 1280);
    EXPECT_EQ(res->tile_mask.height(), 720);
    EXPECT_TRUE(res->tile_px > 0);
    EXPECT_TRUE(res->soil_px > 0);
    // 左上角 HUD 区域应全为 0
    EXPECT_EQ(res->tile_mask.row(20)[20], 0);
}

PETIT_TEST(ChopTilePartialCanopyRequiresTwoFramesWholeImmediate) {
    using namespace petit;
    const Point feet{640, 380};
    const double heading = -std::numbers::pi / 2.0; // 朝屏幕上方行进：左侧为 -X，右侧为 +X
    const double scale = 1.0;

    // 场景 A：右侧完整沙土砖（50x35 = 1750 px >= 1200）-> 单帧立即信任
    Image whole_mask(1280, 720, PixelFormat::Gray8, 0);
    fill_rect_gray(whole_mask, 640 + 80, 380 - 15, 50, 35, 255);
    const auto whole_cands = extract_chop_tile_candidates(whole_mask.view(), feet, heading, scale);
    EXPECT_EQ(whole_cands.size(), static_cast<std::size_t>(1));
    EXPECT_FALSE(whole_cands[0].is_partial);
    EXPECT_EQ(whole_cands[0].side, 1);

    ChopTileTrustTracker tracker;
    const auto trusted_whole = tracker.update_and_filter(whole_cands);
    EXPECT_EQ(trusted_whole.size(), static_cast<std::size_t>(1));
    const auto pick_whole = pick_trusted_chop_station(trusted_whole);
    EXPECT_TRUE(pick_whole.found);
    EXPECT_EQ(pick_whole.side, 1);

    // 场景 B：左侧树冠遮挡半块砖（30x25 = 750 px，450 <= area < 1200，min_side=25 >= 22，fill=1.0 >= 0.45）
    tracker.reset();
    Image partial_mask(1280, 720, PixelFormat::Gray8, 0);
    fill_rect_gray(partial_mask, 640 - 115, 380 - 10, 30, 25, 255);
    const auto p_cands_1 = extract_chop_tile_candidates(partial_mask.view(), feet, heading, scale);
    EXPECT_EQ(p_cands_1.size(), static_cast<std::size_t>(1));
    EXPECT_TRUE(p_cands_1[0].is_partial);
    EXPECT_EQ(p_cands_1[0].side, -1);

    // 第 1 帧：不可直接进站
    const auto trusted_1 = tracker.update_and_filter(p_cands_1);
    EXPECT_TRUE(trusted_1.empty());

    // 第 2 帧连续看到同一半块砖：确认可信允许进站
    const auto trusted_2 = tracker.update_and_filter(p_cands_1);
    EXPECT_EQ(trusted_2.size(), static_cast<std::size_t>(1));
    const auto pick_2 = pick_trusted_chop_station(trusted_2);
    EXPECT_TRUE(pick_2.found);
    EXPECT_EQ(pick_2.side, -1);

    // 场景 C：细长碎边（10x50 = 500 px 但 min_side=10 < 22）-> 必须滤除
    Image sliver_mask(1280, 720, PixelFormat::Gray8, 0);
    fill_rect_gray(sliver_mask, 640 - 105, 380 - 20, 10, 50, 255);
    const auto sliver_cands = extract_chop_tile_candidates(sliver_mask.view(), feet, heading, scale);
    EXPECT_TRUE(sliver_cands.empty());
}

PETIT_TEST(ChopTileCornerOwnLegAnchoringBeatsParallelRoad) {
    using namespace petit;
    constexpr double ox = 640.0;
    constexpr double oy = 380.0;

    // 对齐 #739 回归用例：脚下本腿被角色与树冠遮挡仅露出两段（共 120 行），
    // 200px 外存在一条更长的平行白线（360 行）；LEG_NEAR_PX=100 锚定后本腿必须胜出。
    std::vector<std::pair<int, double>> pts;
    for (int dy = -260; dy < -200; ++dy) pts.emplace_back(static_cast<int>(oy) + dy, ox);
    for (int dy = 90; dy < 150; ++dy) pts.emplace_back(static_cast<int>(oy) + dy, ox);
    std::vector<std::pair<int, double>> far_pts;
    for (int dy = -360; dy < 0; ++dy) far_pts.emplace_back(static_cast<int>(oy) + dy, ox + 200.0);

    std::vector<std::pair<int, double>> combined = pts;
    combined.insert(combined.end(), far_pts.begin(), far_pts.end());

    const auto fit = fit_corner_anchored_leg(combined, ox, oy, 1.0);
    EXPECT_TRUE(fit.has_value());
    EXPECT_TRUE(fit->near_feet);
    EXPECT_TRUE(std::abs(fit->foot_x - ox) < 3.0);

    // 脱线重居中场景（仅有远处平行线时），仍可正常拟合远处线。
    const auto alone = fit_corner_anchored_leg(far_pts, ox, oy, 1.0);
    EXPECT_TRUE(alone.has_value());
    EXPECT_FALSE(alone->near_feet);
    EXPECT_TRUE(std::abs(alone->foot_x - (ox + 200.0)) < 3.0);
}

PETIT_TEST(ChopTileSegmenterOnnxLoadInferAndMissingFallback) {
    using namespace petit;

    // 1. 缺失模型目录 -> 优雅失败（ready() == false），不崩溃
    {
        ResourceResolver empty_resolver(std::filesystem::temp_directory_path() / "petit_nonexistent_chop_tile_dir", {});
        ChopTileSegmenterAI seg;
        std::vector<std::string> warnings;
        EXPECT_FALSE(seg.load_from_resolver(empty_resolver, "auto", 1, &warnings));
        EXPECT_FALSE(seg.ready());
        EXPECT_FALSE(warnings.empty());
    }

    // 2. 真实仓库 chop_tile_seg_int8.onnx / chop_tile_seg.onnx 推理冒烟（当宿主机 ORT DLL 可用时）
    const auto res_root = find_repo_resource_root();
    if (!res_root.empty() && OrtRuntime::instance().available()) {
        ResourceResolver resolver(res_root, {});
        ChopTileSegmenterAI seg;
        std::string resolved_file;
        std::vector<std::string> load_warnings;
        EXPECT_TRUE(seg.load_from_resolver(resolver, "int8", 1, &load_warnings, &resolved_file));
        if (resolved_file != "chop_tile_seg_int8.onnx") {
            std::cerr << "[diag] resolved_file=" << resolved_file << "\n";
            for (const auto& w : load_warnings) {
                std::cerr << "[diag] warning=" << w << "\n";
            }
        }
        EXPECT_TRUE(seg.ready());
        EXPECT_EQ(resolved_file, std::string("chop_tile_seg_int8.onnx"));

        Image frame(1280, 720, PixelFormat::BGR24, 0);
        frame.fill_bgr(60, 140, 70);
        const auto out = seg.segment(frame.view());
        EXPECT_TRUE(out.has_value());
        EXPECT_TRUE(out->from_onnx);
        EXPECT_EQ(out->grid_width, ChopTileSegmenterAI::kInputW);
        EXPECT_EQ(out->grid_height, ChopTileSegmenterAI::kInputH);
        EXPECT_EQ(out->tile_mask.width(), 1280);
        EXPECT_EQ(out->tile_mask.height(), 720);
    }
}

PETIT_TEST(ChopTileHysteresisDualThresholdAndHudIsolation) {
    using namespace petit;
    constexpr int gw = 32;
    constexpr int gh = 20;
    const std::size_t hw = static_cast<std::size_t>(gw) * static_cast<std::size_t>(gh);
    std::vector<float> logits(3u * hw, 0.0f);
    for (std::size_t i = 0; i < hw; ++i) {
        logits[0u * hw + i] = 3.0f;
        logits[1u * hw + i] = -3.0f;
        logits[2u * hw + i] = -3.0f;
    }
    // 像素 (15, 10) 为高置信种子 (prob ~ 0.73 >= 0.50)，相邻 (16, 10) 为中等概率 (prob ~ 0.35 >= 0.25)。
    auto set_prob1 = [&](int x, int y, double p1) {
        const std::size_t idx = static_cast<std::size_t>(y) * gw + x;
        // 设 l0=0, l2=-10, l1=log(p1/(1-p1))
        logits[0u * hw + idx] = 0.0f;
        logits[1u * hw + idx] = static_cast<float>(std::log(p1 / (1.0 - p1)));
        logits[2u * hw + idx] = -10.0f;
    };
    set_prob1(15, 10, 0.75);
    set_prob1(16, 10, 0.35);
    // 孤立低置信噪声 (20, 10) prob=0.35（无 >=0.50 种子相连）-> 必须被剔除
    set_prob1(20, 10, 0.35);

    auto res = ChopTileSegmenterAI::postprocess_logits(
        logits.data(), gw, gh, gw, gh, 0.50, 0.45, /*mask_hud_and_player=*/false, nullptr, 0.25);
    EXPECT_TRUE(res.has_value());
    EXPECT_EQ(res->tile_mask.row(10)[15], 255);
    EXPECT_EQ(res->tile_mask.row(10)[16], 255);
    EXPECT_EQ(res->tile_mask.row(10)[20], 0);
}

PETIT_TEST(ChopTileAiSplitSmallPeekSingleTrustOppositePairAndBehindReveal) {
    using namespace petit;
    const Point feet{640, 380};
    const double heading = -std::numbers::pi / 2.0;
    const double scale = 1.0;

    // 1) AI 露角小块（20x18 = 360 px，280 <= area < 650）在 AI 模式下需两帧确认
    Image peek_mask(1280, 720, PixelFormat::Gray8, 0);
    fill_rect_gray(peek_mask, 640 + 80, 380 - 9, 20, 18, 255);
    const auto peek_cands = extract_chop_tile_candidates(peek_mask.view(), feet, heading, scale, /*using_ai=*/true);
    EXPECT_EQ(peek_cands.size(), static_cast<std::size_t>(1));
    EXPECT_TRUE(peek_cands[0].is_partial);

    ChopTileTrustTracker tracker;
    EXPECT_TRUE(tracker.update_and_filter(peek_cands, 0.0, 0.0, ChopTileThresholds::kTaskAiTrustAreaPx720).empty());
    const auto peek_t2 = tracker.update_and_filter(peek_cands, 0.0, 0.0, ChopTileThresholds::kTaskAiTrustAreaPx720);
    EXPECT_EQ(peek_t2.size(), static_cast<std::size_t>(1));

    // 2) AI 单帧直信（30x25 = 750 px >= 650）-> 首帧即信任
    tracker.reset();
    Image ai_trust_mask(1280, 720, PixelFormat::Gray8, 0);
    fill_rect_gray(ai_trust_mask, 640 - 110, 380 - 10, 30, 25, 255);
    const auto trust_cands = extract_chop_tile_candidates(ai_trust_mask.view(), feet, heading, scale, /*using_ai=*/true);
    EXPECT_EQ(trust_cands.size(), static_cast<std::size_t>(1));
    EXPECT_FALSE(trust_cands[0].is_partial);
    const auto trust_t1 = tracker.update_and_filter(trust_cands, 0.0, 0.0, ChopTileThresholds::kTaskAiTrustAreaPx720);
    EXPECT_EQ(trust_t1.size(), static_cast<std::size_t>(1));

    // 3) 对侧成对点位（沿线差 <= 85px）在 allow_opposite_pair=true 时择近优先不判歧义
    ChopTileCandidate left_c{};
    left_c.side = -1;
    left_c.along_720 = 18.0;
    left_c.area_px_720 = 1500.0;
    left_c.center = {540, 362};
    ChopTileCandidate right_c{};
    right_c.side = 1;
    right_c.along_720 = 6.0;
    right_c.area_px_720 = 1500.0;
    right_c.center = {740, 374};
    const auto opp_pick = pick_trusted_chop_station({left_c, right_c}, 42.0, /*allow_opposite_pair=*/true);
    EXPECT_TRUE(opp_pick.found);
    EXPECT_FALSE(opp_pick.ambiguous);
    EXPECT_TRUE(opp_pick.has_opposite_pair);
    EXPECT_EQ(opp_pick.side, 1);

    // 4) #762 身后晚露点位选取与记忆保护
    ChopTileCandidate behind_c{};
    behind_c.side = -1;
    behind_c.along_720 = -130.0;
    behind_c.area_px_720 = 1600.0;
    behind_c.center = {540, 510};
    const auto br = pick_behind_reveal_station({behind_c}, /*recently_chopped_behind=*/false);
    EXPECT_TRUE(br.found);
    EXPECT_EQ(br.side, -1);
    EXPECT_TRUE(std::abs(br.back_dist_720 - 130.0) < 1e-6);

    // 5) 相邻粘连超框块局部腐蚀拆离
    Image joined(300, 120, PixelFormat::Gray8, 0);
    fill_rect_gray(joined, 10, 30, 75, 50, 255);
    fill_rect_gray(joined, 91, 30, 75, 50, 255);
    fill_rect_gray(joined, 85, 52, 6, 4, 255); // 细桥粘连，总宽 156 > 130
    const Image split = split_oversized_ai_blobs(joined.view(), 1.0);
    EXPECT_EQ(split.row(53)[87], 0);
}

int main() {
    int passed = 0;
    int failed = 0;
    for (const auto& tc : petit::test::registry()) {
        try {
            tc.fn();
            ++passed;
        } catch (const std::exception& ex) {
            ++failed;
            std::cerr << "[FAIL] " << tc.name << ": " << ex.what() << "\n";
        }
    }
    std::cout << "[test_chop_tile_ai] passed=" << passed << " failed=" << failed << "\n";
    return failed == 0 ? 0 : 1;
}
