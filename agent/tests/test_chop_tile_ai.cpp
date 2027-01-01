#include "test_framework.hpp"

#include <cmath>
#include <filesystem>
#include <iostream>
#include <numbers>
#include <string>
#include <utility>
#include <vector>

#include "../src/tasks/woodcutting/chop_tile_ai.hpp"
#include "../src/tasks/woodcutting/woodcut_frame_cache.hpp"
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

    // 2) AI 单帧直信（30x25 = 750 px，属于 [650, 1200) 半块砖）：is_partial=true 受 80px 近距约束，但在脚下行首帧即直信
    tracker.reset();
    Image ai_trust_mask(1280, 720, PixelFormat::Gray8, 0);
    fill_rect_gray(ai_trust_mask, 640 - 110, 380 - 10, 30, 25, 255);
    const auto trust_cands = extract_chop_tile_candidates(ai_trust_mask.view(), feet, heading, scale, /*using_ai=*/true);
    EXPECT_EQ(trust_cands.size(), static_cast<std::size_t>(1));
    EXPECT_TRUE(trust_cands[0].is_partial);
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

    // 4) #762 身后晚露点位选取与上下文守卫
    ChopTileCandidate behind_c{};
    behind_c.side = -1;
    behind_c.along_720 = -130.0;
    behind_c.across_720 = -100.0;
    behind_c.area_px_720 = 1600.0;
    behind_c.center = {540, 510};
    BehindRevealContext br_ctx{};
    br_ctx.behind_px_720 = 200.0;
    br_ctx.leg_pos_px_720 = 200.0;
    const auto br = pick_behind_reveal_station({behind_c}, br_ctx);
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

PETIT_TEST(ChopTileAiPartial750At120RejectedByMaxDy80) {
    using namespace petit;
    const Point feet{640, 380};
    const double heading = -std::numbers::pi / 2.0;

    // 750 px (30x25) 在 AI 模式下属于 [650, 1200) 半块砖：在身后/前方 120px (> 80px) 必须被过滤，
    // 而在脚下行 10px (<= 80px) 保留并单帧直信。
    Image far_behind(1280, 720, PixelFormat::Gray8, 0);
    fill_rect_gray(far_behind, 640 - 110, 380 + 108, 30, 25, 255); // center_y ≈ 500 -> along ≈ -120
    EXPECT_TRUE(extract_chop_tile_candidates(far_behind.view(), feet, heading, 1.0, /*using_ai=*/true).empty());

    Image far_ahead(1280, 720, PixelFormat::Gray8, 0);
    fill_rect_gray(far_ahead, 640 + 80, 380 - 132, 30, 25, 255); // center_y ≈ 260 -> along ≈ +120
    EXPECT_TRUE(extract_chop_tile_candidates(far_ahead.view(), feet, heading, 1.0, /*using_ai=*/true).empty());

    Image near_feet(1280, 720, PixelFormat::Gray8, 0);
    fill_rect_gray(near_feet, 640 + 80, 380 - 22, 30, 25, 255); // center_y ≈ 370 -> along ≈ +10
    const auto cands = extract_chop_tile_candidates(near_feet.view(), feet, heading, 1.0, /*using_ai=*/true);
    EXPECT_EQ(cands.size(), static_cast<std::size_t>(1));
    EXPECT_TRUE(cands[0].is_partial);
    ChopTileTrustTracker tracker;
    const auto trusted = tracker.update_and_filter(cands, 0.0, 0.0, ChopTileThresholds::kTaskAiTrustAreaPx720);
    EXPECT_EQ(trusted.size(), static_cast<std::size_t>(1));
}

PETIT_TEST(ChopMemoryTrackerBoundsShiftAndCornerRotation) {
    using namespace petit;

    // 1. ChopMemoryTracker 记录、匹配、-320..600 遗忘边界与 0.75 前缩旋转
    ChopMemoryTracker mem;
    mem.record(-95.0, 170.0);
    EXPECT_TRUE(mem.is_chopped(-90.0, 175.0));
    EXPECT_FALSE(mem.is_chopped(95.0, 170.0)); // 对侧绝不误判已砍
    mem.shift(0.0, 420.0); // dy -> 590 <= 600 保留
    EXPECT_EQ(mem.size(), static_cast<std::size_t>(1));
    EXPECT_TRUE(mem.is_chopped(-95.0, 590.0));
    mem.shift(0.0, 20.0); // dy -> 610 > 600 遗忘
    EXPECT_EQ(mem.size(), static_cast<std::size_t>(0));

    mem.record(-95.0, -310.0);
    mem.shift(0.0, -5.0); // dy -> -315 >= -320 保留
    EXPECT_EQ(mem.size(), static_cast<std::size_t>(1));
    mem.shift(0.0, -10.0); // dy -> -325 < -320 遗忘
    EXPECT_EQ(mem.size(), static_cast<std::size_t>(0));

    mem.record(90.0, -75.0); // gx=90, gy=-100 -> +90° 右转后 gx'=-100, gy'=-90 -> pred_dy=-67.5
    mem.rotate_quarter_turns(1);
    EXPECT_EQ(mem.size(), static_cast<std::size_t>(1));
    EXPECT_TRUE(std::abs(mem.entries()[0].pred_dx_720 - (-100.0)) < 0.2);
    EXPECT_TRUE(std::abs(mem.entries()[0].pred_dy_720 - (-67.5)) < 0.2);

    // 2. ChopTileTrustTracker::rotate_quarter_turns 对齐上游 0.75 前缩与 [45, 170] / [-260, 85] 过滤
    ChopTileTrustTracker tracker;
    auto mk = [](int side, double across, double along) {
        ChopTileCandidate c{};
        c.side = side;
        c.across_720 = across;
        c.along_720 = along;
        c.area_px_720 = 1600.0;
        return c;
    };
    (void)tracker.update_and_filter({
        mk(1, 90.0, 75.0),   // dy=-75 -> gx=-100 (保留在 [45, 170])
        mk(1, 90.0, 0.0),    // dy=0   -> gx=0 (中心线，丢弃)
        mk(1, 90.0, 15.0),   // dy=-15 -> gx=-20 (< 45，丢弃)
        mk(1, 90.0, 160.0),  // dy=-160 -> gx=-213.3 (> 170 平行路，丢弃)
    });
    tracker.rotate_quarter_turns(1);
    EXPECT_EQ(tracker.tracked_count(), static_cast<std::size_t>(1));
    EXPECT_EQ(tracker.tracked_tiles()[0].side, -1);
    EXPECT_TRUE(std::abs(tracker.tracked_tiles()[0].pred_across_720 - (-100.0)) < 0.2);
    EXPECT_TRUE(std::abs(tracker.tracked_tiles()[0].pred_along_720 - 67.5) < 0.2);
}

PETIT_TEST(BehindRevealGuardsAndTwinRowPreRegister) {
    using namespace petit;
    auto mk = [](int side, double dy, double area = 2400.0) {
        ChopTileCandidate c{};
        c.side = side;
        c.across_720 = (side < 0) ? -95.0 : 95.0;
        c.along_720 = -dy;
        c.area_px_720 = area;
        c.center = {640 + static_cast<int>(c.across_720), 380 + static_cast<int>(dy)};
        return c;
    };

    const auto t_ok = mk(-1, 170.0, 2400.0);
    const auto t_far = mk(1, 230.0, 2400.0);
    BehindRevealContext ctx{};
    ctx.behind_px_720 = 260.0;
    ctx.leg_pos_px_720 = 260.0;

    // 正常择近选中左侧 170px
    const auto picked = pick_behind_reveal_station({t_far, t_ok}, ctx);
    EXPECT_TRUE(picked.found);
    EXPECT_EQ(picked.side, -1);
    EXPECT_TRUE(std::abs(picked.back_dist_720 - 170.0) < 1e-6);

    // 边界拒绝：dy<=85、dy>260、半块(<1200)、身后白线不足(100 < 170-35)、转弯里程不足(180 < 170+20)
    EXPECT_FALSE(pick_behind_reveal_station({mk(-1, 80.0)}, ctx).found);
    EXPECT_FALSE(pick_behind_reveal_station({mk(-1, 280.0)}, BehindRevealContext{300.0, 350.0, {-1e9, -1e9}, nullptr}).found);
    EXPECT_FALSE(pick_behind_reveal_station({mk(-1, 170.0, 800.0)}, ctx).found);
    EXPECT_FALSE(pick_behind_reveal_station({t_ok}, BehindRevealContext{100.0, 260.0, {-1e9, -1e9}, nullptr}).found);
    EXPECT_FALSE(pick_behind_reveal_station({t_ok}, BehindRevealContext{260.0, 180.0, {-1e9, -1e9}, nullptr}).found);

    // 同侧记忆守卫 <= 85px 拦截同侧，但对侧记忆绝不拦截本侧
    ChopMemoryTracker mem_same;
    mem_same.record(-95.0, 110.0); // |110 - 170| = 60 <= 85
    ctx.chop_memory = &mem_same;
    EXPECT_FALSE(pick_behind_reveal_station({t_ok}, ctx).found);

    ChopMemoryTracker mem_other;
    mem_other.record(95.0, 170.0);
    ctx.chop_memory = &mem_other;
    EXPECT_TRUE(pick_behind_reveal_station({t_ok}, ctx).found);

    // 分侧单调水位：仅拦截已清扫侧，允许同排/邻近对侧
    BehindRevealContext wm_ctx{};
    wm_ctx.behind_px_720 = 260.0;
    wm_ctx.leg_pos_px_720 = 300.0;
    wm_ctx.cleared_up_to_720[0] = 200.0; // 左侧 300-170=130 <= 200 拦截
    wm_ctx.cleared_up_to_720[1] = -1e9;  // 右侧 300-230=70 > -1e9 放行
    EXPECT_FALSE(pick_behind_reveal_station({t_ok}, wm_ctx).found);
    const auto east_pick = pick_behind_reveal_station({t_ok, t_far}, wm_ctx);
    EXPECT_TRUE(east_pick.found);
    EXPECT_EQ(east_pick.side, 1);

    // 同排对侧预登记（|twin.dy - dy| <= 45 -> hits=2, misses=0；超出 45px 不登记）
    ChopTileTrustTracker tracker;
    const auto twin_near = mk(1, 195.0, 2200.0); // |195-170|=25 <= 45
    const auto twin_far = mk(1, 240.0, 2200.0);  // |240-170|=70 > 45
    ctx.chop_memory = nullptr;
    const int n_promoted = promote_behind_reveal_twins({t_ok, twin_near, twin_far}, picked, ctx, tracker);
    EXPECT_EQ(n_promoted, 1);
    EXPECT_EQ(tracker.tracked_count(), static_cast<std::size_t>(1));
    EXPECT_EQ(tracker.tracked_tiles()[0].side, 1);
    EXPECT_EQ(tracker.tracked_tiles()[0].hits, 2);
    EXPECT_EQ(tracker.tracked_tiles()[0].misses, 0);
}

PETIT_TEST(UntrustedReadyTileConfirmDoesNotMutateTrustTracker) {
    using namespace petit;
    ChopTileTrustTracker tracker;
    ChopMemoryTracker mem;

    ChopTileCandidate east_real{};
    east_real.side = 1;
    east_real.across_720 = 95.0;
    east_real.along_720 = 10.0;
    east_real.area_px_720 = 1500.0;
    east_real.center = {735, 370};

    // 东侧真砖连续看到 2 帧后被树冠遮挡 2 帧 (misses=2)
    (void)tracker.update_and_filter({east_real});
    (void)tracker.update_and_filter({east_real});
    (void)tracker.update_and_filter({});
    (void)tracker.update_and_filter({});

    ChopTileCandidate west_untrusted{};
    west_untrusted.side = -1;
    west_untrusted.across_720 = -90.0;
    west_untrusted.along_720 = 5.0;
    west_untrusted.area_px_720 = 320.0;
    west_untrusted.is_partial = true;
    west_untrusted.center = {550, 375};

    ChopTileCandidate static_noise{};
    static_noise.side = 1;
    static_noise.across_720 = 110.0;
    static_noise.along_720 = 150.0;
    static_noise.area_px_720 = 300.0;
    static_noise.is_partial = true;
    static_noise.center = {750, 230};

    // 常规循环推进一次：东侧遮挡砖达到 misses=3（仍存活），static_noise 为 hits=1
    (void)tracker.update_and_filter({west_untrusted, static_noise}, 0.0, 0.0, ChopTileThresholds::kTaskAiTrustAreaPx720);
    auto find_track = [&](int side, double along) {
        for (const auto& s : tracker.tracked_tiles()) {
            if (s.side == side && std::abs(s.pred_along_720 - along) < 1.0) return s;
        }
        return ChopTileTrustTracker::SeenTile{};
    };
    EXPECT_EQ(find_track(1, 10.0).misses, 3);
    EXPECT_EQ(find_track(1, 150.0).hits, 1);

    // 原地复核帧西侧露角消失、仅剩 static_noise -> 返回 nullopt，且严禁改动 tracker 中任何 misses/hits
    EXPECT_FALSE(confirm_untrusted_ready_tile(west_untrusted, {static_noise}, mem).has_value());
    EXPECT_EQ(find_track(1, 10.0).misses, 3);
    EXPECT_EQ(find_track(1, 150.0).hits, 1);
    const auto hidden = tracker.find_hidden_ready({640, 380}, -std::numbers::pi / 2.0, 1.0, 54.0, &mem);
    EXPECT_TRUE(hidden.has_value());
    EXPECT_EQ(hidden->side, 1);

    // 若西侧露角在 55px 内复现且不在已砍记忆中 -> 立即确认；加入已砍记忆后拒绝
    ChopTileCandidate reseen = west_untrusted;
    reseen.across_720 = -92.0;
    reseen.along_720 = 2.0;
    const auto ok = confirm_untrusted_ready_tile(west_untrusted, {reseen, static_noise}, mem);
    EXPECT_TRUE(ok.has_value());
    EXPECT_EQ(ok->side, -1);
    EXPECT_EQ(find_track(1, 150.0).hits, 1);

    mem.record(-90.0, -5.0);
    EXPECT_FALSE(confirm_untrusted_ready_tile(west_untrusted, {reseen, static_noise}, mem).has_value());
}

PETIT_TEST(WoodcutFrameCacheFifoClearAndLineSceneResetPr1584) {
    using namespace petit;
    using namespace petit::nav;

    // 1. 全帧 CRC32 内容与上下文匹配（含非连续 stride 视图与单像素修改检测）
    WoodcutFrameCache<int, int> cache(4);
    Image full(10, 6, PixelFormat::Gray8, 0);
    for (int y = 0; y < 6; ++y) {
        for (int x = 0; x < 10; ++x) {
            full.row(y)[x] = static_cast<std::uint8_t>((y * 10 + x) & 0xFF);
        }
    }
    const ImageView sub_view = full.subview(Rect{1, 1, 6, 4}); // stride=10 != width=6
    Image packed_copy = Image::from_view(sub_view);            // stride=6 == width=6
    int seq = 0;
    auto make_val = [&]() { return std::make_shared<int>(++seq); };

    const auto r1 = cache.get_or_compute(sub_view, 1, make_val);
    EXPECT_EQ(cache.get_or_compute(packed_copy.view(), 1, make_val).get(), r1.get());
    EXPECT_TRUE(cache.get_or_compute(sub_view, 2, make_val).get() != r1.get());

    // 修改单像素 -> 缓存未命中，重新计算
    packed_copy.row(2)[3] ^= 1u;
    EXPECT_TRUE(cache.get_or_compute(packed_copy.view(), 1, make_val).get() != r1.get());

    // 2. FIFO 严格按插入顺序淘汰（命中不提升队首）
    WoodcutFrameCache<int, int> fifo(2);
    Image tiny(4, 4, PixelFormat::BGR24, 12);
    const auto first = fifo.get_or_compute(tiny.view(), 1, make_val);
    const auto second = fifo.get_or_compute(tiny.view(), 2, make_val);
    EXPECT_EQ(fifo.get_or_compute(tiny.view(), 1, make_val).get(), first.get());
    const auto latest = fifo.get_or_compute(tiny.view(), 3, make_val);
    EXPECT_EQ(fifo.get_or_compute(tiny.view(), 2, make_val).get(), second.get());
    EXPECT_TRUE(fifo.get_or_compute(tiny.view(), 1, make_val).get() != first.get());
    fifo.clear();
    EXPECT_TRUE(fifo.get_or_compute(tiny.view(), 3, make_val).get() != latest.get());

    // 3. compute 执行中途触发 clear() 时，过时结果不得写回清空后的新缓存
    WoodcutFrameCache<int, int> race_cache(1);
    const auto stale = race_cache.get_or_compute(tiny.view(), 0, [&]() {
        race_cache.clear();
        return make_val();
    });
    EXPECT_TRUE(race_cache.get_or_compute(tiny.view(), 0, make_val).get() != stale.get());

    // 4. WoodcutLineSceneCache 两层缓存共享（line_only -> full）与切换/还原分割器强制重建（#1584 + #777）
    WoodcutLineSceneCache scene(4);
    Image frame(64, 36, PixelFormat::BGR24, 24);
    int line_calls = 0;
    int tile_calls = 0;
    auto run_line = [&]() {
        return scene.get_or_compute_line(frame.view(), 64, 36, [&]() {
            ++line_calls;
            auto res = std::make_shared<InlandSegResult>();
            res->white_line_px = 100;
            return res;
        });
    };
    auto run_tile = [&]() {
        return scene.get_or_compute_tile(frame.view(), 64, 36, 0.50, 0.25, 0.45, [&]() {
            ++tile_calls;
            auto res = std::make_shared<ChopTileSegResult>();
            res->tile_px = 42;
            return res;
        });
    };

    // line_only 先跑 1 次 line、0 次 tile；同帧升级 full 时 line 命中缓存不重算，tile 只算 1 次
    const auto l1 = run_line();
    EXPECT_EQ(line_calls, 1);
    EXPECT_EQ(tile_calls, 0);
    const auto l2 = run_line();
    const auto t1 = run_tile();
    EXPECT_EQ(l2.get(), l1.get());
    EXPECT_EQ(line_calls, 1);
    EXPECT_EQ(tile_calls, 1);
    EXPECT_EQ(run_tile().get(), t1.get());
    EXPECT_EQ(tile_calls, 1);

    // 切换 line_segmenter 再还原为原 tag (0)：必须清空缓存并重建同一帧
    scene.set_line_segmenter_tag(0x1234u);
    scene.set_line_segmenter_tag(0u);
    const auto l3 = run_line();
    EXPECT_TRUE(l3.get() != l1.get());
    EXPECT_EQ(line_calls, 2);

    // 切换 tile_segmenter 再还原为原 tag (0)：同样清空白线与砖块两层场景缓存
    scene.set_tile_segmenter_tag(0x5678u);
    scene.set_tile_segmenter_tag(0u);
    const auto l4 = run_line();
    const auto t2 = run_tile();
    EXPECT_TRUE(l4.get() != l3.get());
    EXPECT_TRUE(t2.get() != t1.get());
    EXPECT_EQ(line_calls, 3);
    EXPECT_EQ(tile_calls, 2);
}

PETIT_TEST(RouteEndCatchupSelectsReadyHiddenAndZeroMarginBehindReadOnly) {
    using namespace petit;
    const Point feet{640, 380};
    const double heading = -std::numbers::pi * 0.5;

    ChopMemoryTracker mem;
    mem.record(-95.0, 10.0); // 左侧 dy=+10 已砍

    ChopTileCandidate chopped_west{};
    chopped_west.side = -1;
    chopped_west.across_720 = -95.0;
    chopped_west.along_720 = -10.0;
    chopped_west.area_px_720 = 1500.0;
    chopped_west.center = {545, 390};

    ChopTileCandidate ready_east{};
    ready_east.side = 1;
    ready_east.across_720 = 100.0;
    ready_east.along_720 = 30.0; // dy = -30 在 [-45, 85] 区间内
    ready_east.area_px_720 = 1500.0;
    ready_east.center = {740, 350};

    // 1. filter_unchopped 只读过滤已砍项，不改动 mem.entries()
    const std::size_t mem_sz_before = mem.size();
    const auto filtered = mem.filter_unchopped({chopped_west, ready_east});
    EXPECT_EQ(mem.size(), mem_sz_before);
    EXPECT_EQ(filtered.size(), static_cast<std::size_t>(1));
    EXPECT_EQ(filtered[0].side, 1);

    // 2. 优先选中脚下旁可信未砍砖（needs_backup = false）
    ChopTileTrustTracker tracker;
    BehindRevealContext bctx{};
    bctx.behind_px_720 = 260.0;
    bctx.leg_pos_px_720 = 175.0;
    const auto p_ready = select_route_end_catchup_tile(
        filtered, tracker, mem, bctx, feet, heading, 1.0, ChopTileThresholds::kTaskAiTrustAreaPx720);
    EXPECT_TRUE(p_ready.found);
    EXPECT_FALSE(p_ready.needs_backup);
    EXPECT_EQ(p_ready.side, 1);

    // 3. 无脚下旁砖时，常规 pick_behind_reveal_station 因 turn_margin=20 拒绝 (leg_pos=175 < 170+20)，
    //    而终点补砍 select_route_end_catchup_tile 使用 turn_margin=0.0 成功召回身后未砍砖 (needs_backup=true)！
    ChopTileCandidate behind_east{};
    behind_east.side = 1;
    behind_east.across_720 = 96.0;
    behind_east.along_720 = -170.0; // dy = +170
    behind_east.area_px_720 = 1500.0;
    behind_east.center = {736, 550};
    EXPECT_FALSE(pick_behind_reveal_station({behind_east}, bctx).found);

    const auto p_behind = select_route_end_catchup_tile(
        {behind_east}, tracker, mem, bctx, feet, heading, 1.0, ChopTileThresholds::kTaskAiTrustAreaPx720);
    EXPECT_TRUE(p_behind.found);
    EXPECT_TRUE(p_behind.needs_backup);
    EXPECT_EQ(p_behind.side, 1);
    EXPECT_NEAR(p_behind.back_dist_720, 170.0, 1e-6);

    // 4. 树冠遮挡隐匿砖优先于身后回退被选中（blind_canopy=true, needs_backup=false）
    ChopTileCandidate tracked_west{};
    tracked_west.side = -1;
    tracked_west.across_720 = -98.0;
    tracked_west.along_720 = -5.0; // dy=+5（注意与 mem=(-95,10) 距离 ~5.8 -> 避开 mem 改放 east）
    tracked_west.side = 1;
    tracked_west.across_720 = 98.0;
    tracked_west.along_720 = 15.0;
    tracked_west.area_px_720 = 1400.0;
    tracked_west.center = {738, 365};
    (void)tracker.update_and_filter({tracked_west});
    (void)tracker.update_and_filter({tracked_west});
    (void)tracker.update_and_filter({}); // 暂时被树冠遮挡

    const auto p_hidden = select_route_end_catchup_tile(
        {behind_east}, tracker, mem, bctx, feet, heading, 1.0, ChopTileThresholds::kTaskAiTrustAreaPx720);
    EXPECT_TRUE(p_hidden.found);
    EXPECT_FALSE(p_hidden.needs_backup);
    EXPECT_TRUE(p_hidden.blind_canopy);
    EXPECT_EQ(p_hidden.side, 1);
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
