#include "petit/blueprint/blueprint_live_runner.hpp"

#include <algorithm>
#include <array>
#include <chrono>
#include <cmath>
#include <cstdint>
#include <fstream>
#include <limits>
#include <set>
#include <sstream>
#include <system_error>
#include <tuple>
#include <utility>

#include "petit/common/math/stats.hpp"
#include "petit/common/text/ascii_str.hpp"
#include "petit/common/vision/motion_observability.hpp"
#include "petit/flower_vision.hpp"
#include "petit/hud_icon_tiny_classifier.hpp"
#include "petit/json_lite.hpp"
#include "petit/nav/bpp_map_rebuild.hpp"
#include "petit/nav/island_cache.hpp"
#include "petit/nav/nav_session.hpp"
#include "petit/nav/start_point_navigator.hpp"
#include "petit/perception/ocr/ocr_utils.hpp"
#include "petit/virtual_joystick.hpp"

namespace petit::blueprint {

namespace {

namespace fs = std::filesystem;

bool rect_contains(const Rect& r, Point pt) noexcept {
    return pt.x >= r.x && pt.x < (r.x + r.w) && pt.y >= r.y && pt.y < (r.y + r.h);
}

struct HsvPixel {
    int h = 0; // 0..179 (OpenCV scale)
    int s = 0; // 0..255
    int v = 0; // 0..255
};

HsvPixel bgr_to_hsv(std::uint8_t b, std::uint8_t g, std::uint8_t r) noexcept {
    const int mx = std::max({static_cast<int>(r), static_cast<int>(g), static_cast<int>(b)});
    const int mn = std::min({static_cast<int>(r), static_cast<int>(g), static_cast<int>(b)});
    const int delta = mx - mn;
    HsvPixel out{};
    out.v = mx;
    if (mx == 0 || delta == 0) {
        out.s = 0;
        out.h = 0;
        return out;
    }
    out.s = (delta * 255) / mx;
    double hue_deg = 0.0;
    if (mx == r) {
        hue_deg = 60.0 * (static_cast<double>(static_cast<int>(g) - static_cast<int>(b)) / static_cast<double>(delta));
        if (hue_deg < 0.0) hue_deg += 360.0;
    } else if (mx == g) {
        hue_deg = 60.0 * (static_cast<double>(static_cast<int>(b) - static_cast<int>(r)) / static_cast<double>(delta) + 2.0);
    } else {
        hue_deg = 60.0 * (static_cast<double>(static_cast<int>(r) - static_cast<int>(g)) / static_cast<double>(delta) + 4.0);
    }
    out.h = std::clamp(static_cast<int>(std::lround(hue_deg * 0.5)), 0, 179);
    return out;
}

bool is_gold_hsv(const HsvPixel& p) noexcept {
    return p.h >= 16 && p.h <= 38 && p.s >= 95 && p.v >= 185;
}

bool is_green_preview_hsv(const HsvPixel& p) noexcept {
    // MuMu 晴天绿草地实测 H≈34..55, S≈70..165, V≈165..185（旧阈值 V>=155 会在草地产生 10745px 假绿框误检）；
    // 实机绿色预览光标为高亮荧光绿（p5 V=193, p50 V=217, S≈95..208），收紧至 H∈[38,85], S>=95, V>=192 可将草地误检压降 39 倍同时保留 93% 真光标面积。
    return p.h >= 38 && p.h <= 85 && p.s >= 95 && p.v >= 192;
}

bool is_red_blocked_hsv(const HsvPixel& p) noexcept {
    // 严格限定高饱和纯红/洋红预览框色相，避开游戏内 29 种路砖中沙土(H~16)/陶红(H~10..15)地砖的误干扰。
    return (p.h <= 8 || p.h >= 170) && p.s >= 135 && p.v >= 165;
}

bool is_cream_lit_hsv(const HsvPixel& p) noexcept {
    return p.v >= 208 && p.s <= 48;
}

std::string strip_spaces_and_punct(std::string_view raw) {
    std::string out;
    out.reserve(raw.size());
    for (std::size_t i = 0; i < raw.size(); ++i) {
        const unsigned char c = static_cast<unsigned char>(raw[i]);
        if (c <= 0x20 || c == ':' || c == ';' || c == '.' || c == ',' || c == '|' ||
            c == '[' || c == ']' || c == '(' || c == ')') {
            continue;
        }
        out.push_back(static_cast<char>(c));
    }
    return out;
}

std::int64_t now_epoch_ms() noexcept {
    using namespace std::chrono;
    return duration_cast<milliseconds>(system_clock::now().time_since_epoch()).count();
}

std::vector<RoadMaterialEntry> built_in_road_materials() {
    return {
        {"tile-00-wild-sand", 0, "A", "野趣沙土路", "Wild Sand Path", {"野趣沙土"}, "sand"},
        {"tile-01-raw-sand", 1, "B", "原始沙土路", "Raw Sand Path", {"原始沙土", "沙土路", "local-sand"}, "sand"},
        {"tile-02-farm-soil", 2, "C", "耕种土路", "Farm Soil Path", {"耕种土", "农田土路", "local-farm"}, "earth"},
        {"tile-03-blue-checker", 3, "D", "蓝色棋格路", "Blue Checker Path", {"蓝色棋格", "蓝棋格路"}, "blue"},
        {"tile-04-classic-wood", 4, "E", "经典木纹砖路", "Classic Wood Brick", {"经典木纹砖", "木纹砖路"}, "wood"},
        {"tile-05-classic-mosaic", 5, "F", "经典拼花砖路", "Classic Mosaic Brick", {"经典拼花砖", "拼花砖路"}, "cream"},
        {"tile-06-plaza-stone", 6, "G", "广场石砖路", "Plaza Stone Brick", {"广场石砖"}, "stone"},
        {"tile-07-diamond-mosaic", 7, "H", "菱形拼花砖路", "Diamond Mosaic Brick", {"菱形拼花砖"}, "cream"},
        {"tile-08-fan-brick", 8, "I", "扇形拼砖路", "Fan Stone Brick", {"扇形拼砖", "fan_stone"}, "green"},
        {"tile-09-green-checker", 9, "J", "绿色棋格路", "Green Checker Path", {"绿色棋格", "绿棋格路", "local-checker"}, "green"},
        {"tile-10-ripple-terracotta", 10, "K", "波纹陶土砖路", "Ripple Terracotta", {"波纹陶土砖"}, "terracotta"},
        {"tile-11-park-stone", 11, "L", "公园石板路", "Park Stone Slab", {"公园石板", "path-park-stone"}, "stone"},
        {"tile-12-pink-checker", 12, "M", "粉色棋格路", "Pink Checker Path", {"粉色棋格", "粉棋格路"}, "pink"},
        {"tile-13-yellow-checker", 13, "N", "黄色棋格路", "Yellow Checker Path", {"黄色棋格", "黄棋格路"}, "yellow"},
        {"tile-14-flower-path", 14, "O", "花径砖路", "Flower Brick Path", {"花径砖"}, "earth"},
        {"tile-15-courtyard-gravel", 15, "P", "庭院碎石路", "Courtyard Gravel", {"庭院碎石", "path-garden-stone"}, "sand"},
        {"tile-16-rhombus-flower", 16, "Q", "菱花砖路", "Rhombus Flower Brick", {"菱花砖"}, "red"},
        {"tile-17-grid-red-brick", 17, "R", "井格红砖路", "Grid Red Brick", {"井格红砖"}, "red"},
        {"tile-18-warm-yellow-brick", 18, "S", "暖黄石砖路", "Warm Yellow Stone", {"暖黄石砖", "local-brick"}, "yellow"},
        {"tile-19-brocade-brick", 19, "T", "锦花砖路", "Brocade Brick Path", {"锦花砖"}, "pink"},
        {"tile-20-starlight-stone", 20, "U", "灿烂星石路", "Starlight Stone Path", {"灿烂星石"}, "green"},
        {"tile-21-retro-street", 21, "V", "复古街区路", "Retro Street Path", {"复古街区", "retro_street"}, "terracotta"},
        {"tile-22-resort-wave", 22, "W", "度假海浪路", "Resort Wave Path", {"度假海浪"}, "cyan"},
        {"tile-23-simple-brick", 23, "X", "朴素砖路", "Simple Brick Path", {"朴素砖", "path-simple-brick"}, "earth"},
        {"tile-24-flowerbed-path", 24, "Y", "简易花坛路", "Simple Flowerbed Path", {"简易花坛"}, "red"},
        {"tile-25-square-brick", 25, "Z", "四方砖路", "Square Brick Path", {"四方砖", "square_stone"}, "stone"},
        {"tile-26-urban-asphalt", 26, "AA", "城市柏油路", "Urban Asphalt Road", {"城市柏油", "柏油路", "urban_asphalt"}, "dark"},
        {"tile-27-ripple-red-brick", 27, "AB", "波纹红砖路", "Ripple Red Brick", {"波纹红砖"}, "terracotta"},
        {"tile-28-meadow-flower", 28, "AC", "花野栖居花径路", "Meadow Flower Path", {"花野栖居花径", "花野花径"}, "green"},
    };
}

std::optional<std::string> read_small_text_file(const fs::path& path, std::size_t max_bytes = 4u * 1024u * 1024u) {
    std::error_code ec;
    if (!fs::is_regular_file(path, ec) || ec) return std::nullopt;
    const auto sz = fs::file_size(path, ec);
    if (ec || sz > max_bytes) return std::nullopt;
    std::ifstream ifs(path, std::ios::binary);
    if (!ifs.is_open()) return std::nullopt;
    std::string text(static_cast<std::size_t>(sz), '\0');
    if (sz > 0 && !ifs.read(text.data(), static_cast<std::streamsize>(sz))) return std::nullopt;
    if (text.size() >= 3u &&
        static_cast<unsigned char>(text[0]) == 0xEFu &&
        static_cast<unsigned char>(text[1]) == 0xBBu &&
        static_cast<unsigned char>(text[2]) == 0xBFu) {
        text.erase(0, 3);
    }
    return text;
}

// 从持久化蓝图包中编译纯铺装 RoadBuildPlan（仅在无快照且用户显式关闭 verify_island_match 并开启 skip_unknown 时启用，仍严守 KEEP 保护区）。
struct DirectMultiLayerPlans {
    bool has_terrain_shaping = false;
    int uniform_flat_level = 2;
    ElevationBuildPlan elevation_plan{};
    WaterBuildPlan water_plan{};
    RoadBuildPlan road_plan{};
};

std::optional<DirectMultiLayerPlans> compile_direct_multi_layer_plans_from_pack(const fs::path& overrides_dir,
                                                                                std::string_view pack_id,
                                                                                int default_baseline_level = 2) {
    if (overrides_dir.empty() || !is_safe_blueprint_pack_id(pack_id)) {
        return std::nullopt;
    }
    const fs::path pack_file = overrides_dir / "blueprints" / (std::string(pack_id) + ".json");
    const auto raw = read_small_text_file(pack_file);
    if (!raw.has_value()) return std::nullopt;
    const auto parsed = parse_json(*raw);
    if (!parsed.ok() || !parsed.value.is_object()) return std::nullopt;
    const auto& root = parsed.value;

    std::set<WorldCell, RoadCellLess> protected_cells;
    auto collect_rects = [&](const JsonValue* arr) {
        if (arr == nullptr || !arr->is_array()) return;
        for (const auto& item : arr->as_array()) {
            if (!item.is_object()) continue;
            const auto* gx = item.find("gx");
            const auto* gz = item.find("gz");
            const auto* w = item.find("width");
            const auto* h = item.find("height");
            if (!gx || !gz || !w || !h || !gx->is_number() || !gz->is_number() || !w->is_number() || !h->is_number()) {
                continue;
            }
            const int x0 = gx->as_int();
            const int z0 = gz->as_int();
            const int rw = std::clamp(w->as_int(), 0, 512);
            const int rh = std::clamp(h->as_int(), 0, 512);
            for (int dx = 0; dx < rw; ++dx) {
                for (int dz = 0; dz < rh; ++dz) {
                    protected_cells.insert(WorldCell{x0 + dx, z0 + dz});
                }
            }
        }
    };
    collect_rects(root.find("protected"));
    collect_rects(root.find("protectedZones"));
    collect_rects(root.find("protected_zones"));

    const auto* targets = root.find("targets");
    if (targets == nullptr || !targets->is_array()) return std::nullopt;

    std::vector<TerrainCellPlanItem> elev_items;
    std::vector<WaterCellPlanItem> water_items;
    std::vector<RoadCellPlanItem> road_items;
    bool has_bare_terrain_target = false;
    bool has_explicit_terrain_tag = false;
    std::set<int> observed_levels;

    for (const auto& t : targets->as_array()) {
        if (!t.is_object()) continue;
        const auto* kind_v = t.find("kind");
        if (kind_v != nullptr && kind_v->is_string() && kind_v->as_string() != "terrain") {
            continue;
        }
        const auto* set_v = t.find("set");
        if (set_v == nullptr || !set_v->is_object()) continue;

        const auto* gx_v = t.find("gx");
        const auto* gz_v = t.find("gz");
        const auto* w_v = t.find("width");
        const auto* h_v = t.find("height");
        if (!gx_v || !gz_v || !w_v || !h_v) continue;
        const int gx0 = gx_v->as_int();
        const int gz0 = gz_v->as_int();
        const int tw = std::clamp(w_v->as_int(), 1, 256);
        const int th = std::clamp(h_v->as_int(), 1, 256);
        const std::string tid = t.find("id") && t.find("id")->is_string() ? t.find("id")->as_string() : "bp";

        std::optional<int> opt_level;
        if (const auto* lv = set_v->find("buildLevel"); lv && lv->is_number()) opt_level = lv->as_int();
        else if (const auto* lv2 = set_v->find("build_level"); lv2 && lv2->is_number()) opt_level = lv2->as_int();
        if (opt_level.has_value()) observed_levels.insert(*opt_level);

        std::optional<bool> opt_water;
        if (const auto* wv = set_v->find("waterPresent"); wv && wv->is_bool()) opt_water = wv->as_bool();
        else if (const auto* wv2 = set_v->find("water_present"); wv2 && wv2->is_bool()) opt_water = wv2->as_bool();

        std::string terrain_tag;
        if (const auto* tv = set_v->find("terrainTag"); tv && tv->is_string()) terrain_tag = tv->as_string();
        else if (const auto* tv2 = set_v->find("terrain_tag"); tv2 && tv2->is_string()) terrain_tag = tv2->as_string();
        if (terrain_tag == "terrain" || terrain_tag == "elevation" || terrain_tag == "water" ||
            terrain_tag == "hill" || terrain_tag == "pit" ||
            terrain_tag == "flatten_raise" || terrain_tag == "flatten_lower" || terrain_tag == "clear_road") {
            has_explicit_terrain_tag = true;
        }

        std::string mat_id;
        if (const auto* mv = set_v->find("materialId"); mv && mv->is_string()) mat_id = mv->as_string();
        else if (const auto* mv2 = set_v->find("material_id"); mv2 && mv2->is_string()) mat_id = mv2->as_string();
        if (terrain_tag == "clear_road" && mat_id.empty()) {
            mat_id = "__CLEAR__";
        }

        std::string color_id;
        if (const auto* cv = set_v->find("colorId"); cv && cv->is_string()) color_id = cv->as_string();
        else if (const auto* cv2 = set_v->find("color_id"); cv2 && cv2->is_string()) color_id = cv2->as_string();
        std::string stamp_id;
        if (const auto* sv = set_v->find("stampId"); sv && sv->is_string()) stamp_id = sv->as_string();
        else if (const auto* sv2 = set_v->find("stamp_id"); sv2 && sv2->is_string()) stamp_id = sv2->as_string();

        if (mat_id.empty() && opt_level.has_value()) {
            has_bare_terrain_target = true;
        }

        std::optional<int> explicit_cur_level;
        if (const auto* clv = set_v->find("currentBuildLevel"); clv && clv->is_number()) explicit_cur_level = clv->as_int();
        else if (const auto* clv2 = set_v->find("current_build_level"); clv2 && clv2->is_number()) explicit_cur_level = clv2->as_int();
        else if (terrain_tag == "flatten_raise") explicit_cur_level = 1;
        else if (terrain_tag == "flatten_lower") explicit_cur_level = 3;

        for (int dx = 0; dx < tw; ++dx) {
            for (int dz = 0; dz < th; ++dz) {
                const WorldCell wc{gx0 + dx, gz0 + dz};
                if (opt_level.has_value()) {
                    elev_items.push_back(TerrainCellPlanItem{wc, *opt_level, explicit_cur_level, tid});
                }
                if (opt_water.has_value()) {
                    water_items.push_back(WaterCellPlanItem{wc, opt_level.value_or(default_baseline_level), *opt_water, tid});
                }
                if (!mat_id.empty()) {
                    RoadCellPlanItem item{};
                    item.cell = wc;
                    item.build_level = opt_level.value_or(default_baseline_level);
                    item.material_id = mat_id;
                    item.color_id = color_id;
                    item.stamp_id = stamp_id;
                    item.target_id = tid;
                    road_items.push_back(std::move(item));
                }
            }
        }
    }

    if (elev_items.empty() && water_items.empty() && road_items.empty()) {
        return std::nullopt;
    }

    DirectMultiLayerPlans out{};
    // 零回归识别：纯平面 2D 路砖蓝图（全部格均有路砖材质、无水域、无裸地形改造、且统一单一 buildLevel 如旧版默认值 1）
    // 绝不触发山体升降，避免把现有平面拼豆图在 2 层高原上误挖成 1 层深坑！
    out.has_terrain_shaping =
        !water_items.empty() || has_bare_terrain_target || has_explicit_terrain_tag || (observed_levels.size() >= 2u);
    out.uniform_flat_level = observed_levels.empty() ? default_baseline_level : *observed_levels.begin();

    if (out.has_terrain_shaping && !elev_items.empty()) {
        ElevationBuildCompileOptions eopts{};
        eopts.default_baseline_level = default_baseline_level;
        eopts.protected_cells = protected_cells;
        out.elevation_plan = compile_elevation_build_plan(elev_items, eopts);
    }
    if (!water_items.empty()) {
        WaterBuildCompileOptions wopts{};
        wopts.protected_cells = protected_cells;
        out.water_plan = compile_water_build_plan(water_items, wopts);
    }
    if (!road_items.empty()) {
        RoadBuildCompileOptions ropts{};
        ropts.protected_cells = protected_cells;
        out.road_plan = compile_road_build_plan(road_items, ropts);
    }
    return out;
}

using JournalKey = std::tuple<std::string, int, std::string, int, int>;

JournalKey make_journal_key(const LiveJournalEntry& e) {
    return {e.blueprint_id, e.revision, e.target_id, e.gx, e.gz};
}

// --------------------------- 单应正射投影移镜追踪与全局世界拼接闭环 (Zero-Drift SLAM) ---------------------------
// 将 3D 透视画面经标定后的 3x3 单应性矩阵 H 矫正为 10px/格 的顶视正射网格：
// 1. 彻底消除俯视梯形缩放（顶部 68px -> 底部 78px）与 ~2.5° 偏航倾斜，令 X/Y/斜向移镜均变为纯刚体 2D 平移；
// 2. 自动屏蔽绿/红预览光标（并膨胀 2 格像素防边缘渗漏），杜绝光标跳变污染配准；
// 3. 持续拼接全局正射世界马赛克，在每次移镜后直接对准初始地标与已铺砖块做闭环重定位，实现跨多视口零累积漂移。
constexpr int kOrthoPpc = 10;
constexpr double kOrthoRxMin = -5.5;
constexpr double kOrthoRzMax = 2.5;
constexpr int kOrthoW = 110;
constexpr int kOrthoH = 50;

struct OrthoPatch {
    std::vector<std::uint8_t> bgr;  // kOrthoW * kOrthoH * 3
    std::vector<std::uint8_t> mask; // kOrthoW * kOrthoH (1 = valid non-cursor ground)
    int valid_px = 0;
};

struct OrthoShiftResult {
    bool valid = false;
    double d_cam_gx = 0.0; // 镜头世界 X 增量（正值=镜头向东）
    double d_cam_gz = 0.0; // 镜头世界 Z 增量（正值=镜头向北）
    double r1 = 0.0;       // 全局最优三通道零均值归一化互相关 (ZNCC)
    double r2 = 0.0;       // 距最优峰 >= 0.6 格的次优旁瓣相关系数（抗周期混叠判据）
    int overlap_px = 0;
};

OrthoPatch warp_frame_to_ortho(const ImageView& frame,
                               const RoadViewportCalibration& calib,
                               int ground_level = std::numeric_limits<int>::min()) {
    OrthoPatch out{};
    out.bgr.assign(static_cast<std::size_t>(kOrthoW * kOrthoH * 3), 0u);
    out.mask.assign(static_cast<std::size_t>(kOrthoW * kOrthoH), 0u);
    if (frame.empty() || frame.channels() < 3 || frame.width() < 800 || frame.height() < 500) {
        return out;
    }

    const int fw = frame.width();
    const int fh = frame.height();
    const int ch = frame.channels();
    std::vector<std::uint8_t> in_bounds(static_cast<std::size_t>(kOrthoW * kOrthoH), 0u);
    std::vector<std::uint8_t> cursor(static_cast<std::size_t>(kOrthoW * kOrthoH), 0u);

    const double lin_cx = calib.anchor_px_x +
                          (calib.cam_anchor_gx - static_cast<double>(calib.anchor_cell.gx)) * calib.cell_w_px;
    const double lin_cy = calib.anchor_px_y -
                          (calib.cam_anchor_gz - static_cast<double>(calib.anchor_cell.gz)) * calib.cell_h_px;
    const int eff_lvl = (ground_level == std::numeric_limits<int>::min()) ? calib.reference_build_level : ground_level;
    const int dl = eff_lvl - calib.reference_build_level;
    const double scale_x =
        (dl == 0) ? 1.0
                  : std::clamp(1.0 + static_cast<double>(dl) * calib.elevation_parallax_x_scale_per_level, 0.75, 1.30);
    const double dy_lvl = static_cast<double>(dl) * calib.elevation_parallax_y_px_per_level;

    for (int v = 0; v < kOrthoH; ++v) {
        const double rz = kOrthoRzMax - (static_cast<double>(v) + 0.5) / static_cast<double>(kOrthoPpc);
        for (int u = 0; u < kOrthoW; ++u) {
            const double rx = kOrthoRxMin + (static_cast<double>(u) + 0.5) / static_cast<double>(kOrthoPpc);
            double sx = 0.0;
            double sy = 0.0;
            if (calib.has_homography) {
                const auto& h = calib.homography;
                const double den = h[6] * rx + h[7] * rz + h[8];
                if (std::abs(den) < 1e-9) continue;
                sx = (h[0] * rx + h[1] * rz + h[2]) / den;
                sy = (h[3] * rx + h[4] * rz + h[5]) / den;
            } else {
                sx = lin_cx + rx * calib.cell_w_px;
                sy = lin_cy - rz * calib.cell_h_px;
            }
            if (dl != 0) {
                sx = 640.0 + (sx - 640.0) * scale_x;
                sy = sy + dy_lvl;
            }
            if (sx < 225.0 || sx > 1055.0 || sy < 115.0 || sy > 425.0) continue;
            const int x0 = static_cast<int>(std::floor(sx));
            const int y0 = static_cast<int>(std::floor(sy));
            if (x0 < 0 || y0 < 0 || x0 + 1 >= fw || y0 + 1 >= fh) continue;
            const double fx = sx - static_cast<double>(x0);
            const double fy = sy - static_cast<double>(y0);
            const std::uint8_t* r0 = frame.row(y0);
            const std::uint8_t* r1 = frame.row(y0 + 1);
            const std::uint8_t* p00 = r0 + x0 * ch;
            const std::uint8_t* p10 = r0 + (x0 + 1) * ch;
            const std::uint8_t* p01 = r1 + x0 * ch;
            const std::uint8_t* p11 = r1 + (x0 + 1) * ch;
            const double w00 = (1.0 - fx) * (1.0 - fy);
            const double w10 = fx * (1.0 - fy);
            const double w01 = (1.0 - fx) * fy;
            const double w11 = fx * fy;
            const std::uint8_t b = static_cast<std::uint8_t>(std::clamp(
                std::lround(w00 * p00[0] + w10 * p10[0] + w01 * p01[0] + w11 * p11[0]), 0l, 255l));
            const std::uint8_t g = static_cast<std::uint8_t>(std::clamp(
                std::lround(w00 * p00[1] + w10 * p10[1] + w01 * p01[1] + w11 * p11[1]), 0l, 255l));
            const std::uint8_t r = static_cast<std::uint8_t>(std::clamp(
                std::lround(w00 * p00[2] + w10 * p10[2] + w01 * p01[2] + w11 * p11[2]), 0l, 255l));

            const std::size_t idx = static_cast<std::size_t>(v * kOrthoW + u);
            out.bgr[idx * 3 + 0] = b;
            out.bgr[idx * 3 + 1] = g;
            out.bgr[idx * 3 + 2] = r;
            in_bounds[idx] = 1u;

            const HsvPixel hsv = bgr_to_hsv(b, g, r);
            if (is_green_preview_hsv(hsv) || is_red_blocked_hsv(hsv)) {
                cursor[idx] = 1u;
            }
        }
    }

    // 膨胀绿/红光标掩码 ±2 正射像素，彻底消除光标半透明边缘干扰
    auto build_mask = [&](const std::vector<std::uint8_t>& cur_flags) {
        std::fill(out.mask.begin(), out.mask.end(), 0u);
        out.valid_px = 0;
        for (int v = 0; v < kOrthoH; ++v) {
            for (int u = 0; u < kOrthoW; ++u) {
                const std::size_t idx = static_cast<std::size_t>(v * kOrthoW + u);
                if (!in_bounds[idx]) continue;
                bool near_cursor = false;
                const int y0 = std::max(0, v - 2);
                const int y1 = std::min(kOrthoH - 1, v + 2);
                const int x0 = std::max(0, u - 2);
                const int x1 = std::min(kOrthoW - 1, u + 2);
                for (int yy = y0; yy <= y1 && !near_cursor; ++yy) {
                    const int row_off = yy * kOrthoW;
                    for (int xx = x0; xx <= x1; ++xx) {
                        if (cur_flags[static_cast<std::size_t>(row_off + xx)]) {
                            near_cursor = true;
                            break;
                        }
                    }
                }
                if (!near_cursor) {
                    out.mask[idx] = 1u;
                    ++out.valid_px;
                }
            }
        }
    };
    build_mask(cursor);
    // 晴天强光照 3 层草地高光保护：真实 1x1/3x3 绿框仅占 ~100..900 正射像素；
    // 若常规绿框掩码把有效地面压缩到 <1600px，说明强日照草坪误触绿框色域，
    // 自动切换为仅屏蔽高饱和荧光绿 (V>=215, S>=120) 与纯红阻挡框，杜绝 correlate_ortho_patches 退化为 r1=0！
    if (out.valid_px < 1600) {
        std::vector<std::uint8_t> strict_cursor(static_cast<std::size_t>(kOrthoW * kOrthoH), 0u);
        for (int i = 0; i < kOrthoW * kOrthoH; ++i) {
            const std::size_t idx = static_cast<std::size_t>(i);
            if (!in_bounds[idx]) continue;
            const HsvPixel hsv = bgr_to_hsv(out.bgr[idx * 3 + 0], out.bgr[idx * 3 + 1], out.bgr[idx * 3 + 2]);
            const bool neon_green = (hsv.h >= 42 && hsv.h <= 85 && hsv.s >= 120 && hsv.v >= 215);
            if (neon_green || is_red_blocked_hsv(hsv)) {
                strict_cursor[idx] = 1u;
            }
        }
        build_mask(strict_cursor);
    }
    return out;
}

OrthoShiftResult correlate_ortho_patches(const OrthoPatch& ref,
                                         const OrthoPatch& cur,
                                         int max_du,
                                         int max_dv,
                                         int min_overlap_px = 420) {
    OrthoShiftResult res{};
    if (ref.valid_px < min_overlap_px || cur.valid_px < min_overlap_px) return res;

    constexpr int kN = kOrthoW * kOrthoH;
    std::array<double, 3> mean_a{0.0, 0.0, 0.0};
    std::array<double, 3> mean_b{0.0, 0.0, 0.0};
    for (int i = 0; i < kN; ++i) {
        if (ref.mask[static_cast<std::size_t>(i)]) {
            mean_a[0] += ref.bgr[static_cast<std::size_t>(i) * 3 + 0];
            mean_a[1] += ref.bgr[static_cast<std::size_t>(i) * 3 + 1];
            mean_a[2] += ref.bgr[static_cast<std::size_t>(i) * 3 + 2];
        }
        if (cur.mask[static_cast<std::size_t>(i)]) {
            mean_b[0] += cur.bgr[static_cast<std::size_t>(i) * 3 + 0];
            mean_b[1] += cur.bgr[static_cast<std::size_t>(i) * 3 + 1];
            mean_b[2] += cur.bgr[static_cast<std::size_t>(i) * 3 + 2];
        }
    }
    for (int c = 0; c < 3; ++c) {
        mean_a[c] /= static_cast<double>(ref.valid_px);
        mean_b[c] /= static_cast<double>(cur.valid_px);
    }

    std::vector<float> fa(static_cast<std::size_t>(kN * 3), 0.0f);
    std::vector<float> fb(static_cast<std::size_t>(kN * 3), 0.0f);
    for (int i = 0; i < kN; ++i) {
        if (ref.mask[static_cast<std::size_t>(i)]) {
            for (int c = 0; c < 3; ++c) {
                fa[static_cast<std::size_t>(i) * 3 + c] =
                    static_cast<float>(ref.bgr[static_cast<std::size_t>(i) * 3 + c] - mean_a[c]);
            }
        }
        if (cur.mask[static_cast<std::size_t>(i)]) {
            for (int c = 0; c < 3; ++c) {
                fb[static_cast<std::size_t>(i) * 3 + c] =
                    static_cast<float>(cur.bgr[static_cast<std::size_t>(i) * 3 + c] - mean_b[c]);
            }
        }
    }

    auto eval_shift = [&](int du, int dv, int stride, int& out_cnt) -> double {
        const int ya0 = std::max(0, -dv);
        const int ya1 = std::min(kOrthoH, kOrthoH - dv);
        const int xa0 = std::max(0, -du);
        const int xa1 = std::min(kOrthoW, kOrthoW - du);
        double num = 0.0;
        double daa = 0.0;
        double dbb = 0.0;
        int cnt = 0;
        for (int ya = ya0; ya < ya1; ya += stride) {
            const int yb = ya + dv;
            const int row_a = ya * kOrthoW;
            const int row_b = yb * kOrthoW;
            for (int xa = xa0; xa < xa1; xa += stride) {
                const int idx_a = row_a + xa;
                const int idx_b = row_b + xa + du;
                if (!ref.mask[static_cast<std::size_t>(idx_a)] || !cur.mask[static_cast<std::size_t>(idx_b)]) {
                    continue;
                }
                const float* pa = fa.data() + idx_a * 3;
                const float* pb = fb.data() + idx_b * 3;
                num += static_cast<double>(pa[0] * pb[0] + pa[1] * pb[1] + pa[2] * pb[2]);
                daa += static_cast<double>(pa[0] * pa[0] + pa[1] * pa[1] + pa[2] * pa[2]);
                dbb += static_cast<double>(pb[0] * pb[0] + pb[1] * pb[1] + pb[2] * pb[2]);
                ++cnt;
            }
        }
        out_cnt = cnt;
        const int req = std::max(60, min_overlap_px / (stride * stride));
        if (cnt < req || daa < 1.0 || dbb < 1.0) return -2.0;
        return num / std::sqrt(daa * dbb);
    };

    // 第 1 阶段（粗搜）：步长 2、采样跨度 2 扫遍全域，保留前 10 个空间分离峰（兼顾主峰与 >=0.9 格外的强旁瓣）
    struct Peak {
        double r = -2.0;
        int du = 0;
        int dv = 0;
        int cnt = 0;
    };
    std::vector<Peak> coarse;
    coarse.reserve(static_cast<std::size_t>((max_du + 1) * (max_dv + 1)));
    for (int dv = -max_dv; dv <= max_dv; dv += 2) {
        for (int du = -max_du; du <= max_du; du += 2) {
            int cnt = 0;
            const double r = eval_shift(du, dv, 2, cnt);
            if (r > -1.5) {
                coarse.push_back(Peak{r, du, dv, cnt});
            }
        }
    }
    if (coarse.empty()) return res;
    std::sort(coarse.begin(), coarse.end(), [](const Peak& a, const Peak& b) { return a.r > b.r; });

    std::vector<Peak> seeds;
    for (const auto& p : coarse) {
        bool near_existing = false;
        for (const auto& s : seeds) {
            if (std::max(std::abs(p.du - s.du), std::abs(p.dv - s.dv)) < 6) {
                near_existing = true;
                break;
            }
        }
        if (!near_existing) {
            seeds.push_back(p);
            if (seeds.size() >= 10u) break;
        }
    }

    // 第 2 阶段（精搜）：在各候选峰 ±2 正射像素内按全分辨率 stride=1 精确评估（确保 r1 与 r2 同口径，绝不出现 r2 > r1！）
    const int gw = max_du * 2 + 1;
    const int gh = max_dv * 2 + 1;
    std::vector<double> fine_grid(static_cast<std::size_t>(gw * gh), -2.0);
    std::vector<int> fine_cnt(static_cast<std::size_t>(gw * gh), 0);
    auto eval_fine = [&](int du, int dv) -> double {
        if (du < -max_du || du > max_du || dv < -max_dv || dv > max_dv) return -2.0;
        const std::size_t gi = static_cast<std::size_t>((dv + max_dv) * gw + (du + max_du));
        if (fine_grid[gi] > -1.5) return fine_grid[gi];
        int cnt = 0;
        const double r = eval_shift(du, dv, 1, cnt);
        fine_grid[gi] = r;
        fine_cnt[gi] = cnt;
        return r;
    };

    Peak best{};
    for (const auto& s : seeds) {
        for (int dv = s.dv - 2; dv <= s.dv + 2; ++dv) {
            for (int du = s.du - 2; du <= s.du + 2; ++du) {
                const double r = eval_fine(du, dv);
                if (r > best.r) {
                    const std::size_t gi = static_cast<std::size_t>((dv + max_dv) * gw + (du + max_du));
                    best = Peak{r, du, dv, fine_cnt[gi]};
                }
            }
        }
    }
    if (best.r <= -1.5) return res;

    // 仅统计距主峰 >= 0.9 格（>= 9 正射像素，避开主峰自身砖宽肩部）且同口径 stride=1 的次优竞争峰相关系数
    double second_r = -1.0;
    for (int dv = -max_dv; dv <= max_dv; ++dv) {
        for (int du = -max_du; du <= max_du; ++du) {
            if (std::max(std::abs(du - best.du), std::abs(dv - best.dv)) < 9) continue;
            const double r = fine_grid[static_cast<std::size_t>((dv + max_dv) * gw + (du + max_du))];
            if (r > second_r) second_r = r;
        }
    }
    // 兜底：若粗搜前 6 个远离主峰 >=9px 的点尚未做全分辨率评估，则补做一次 stride=1 精评防止漏掉竞争旁瓣
    int extra_checked = 0;
    for (const auto& p : coarse) {
        if (std::max(std::abs(p.du - best.du), std::abs(p.dv - best.dv)) < 9) continue;
        const double r = eval_fine(p.du, p.dv);
        if (r > second_r) second_r = r;
        if (++extra_checked >= 6) break;
    }

    // 第 3 阶段：1D 抛物线亚像素峰值细化（精度 ~0.02 格 / ~1.5px）
    auto parabolic_delta = [](double rm, double r0, double rp) -> double {
        if (rm <= -1.5 || rp <= -1.5 || r0 < rm || r0 < rp) return 0.0;
        const double den = 2.0 * (rm - 2.0 * r0 + rp);
        if (std::abs(den) < 1e-6) return 0.0;
        return std::clamp((rm - rp) / den, -0.5, 0.5);
    };
    const double sub_u = parabolic_delta(eval_fine(best.du - 1, best.dv), best.r, eval_fine(best.du + 1, best.dv));
    const double sub_v = parabolic_delta(eval_fine(best.du, best.dv - 1), best.r, eval_fine(best.du, best.dv + 1));

    res.valid = true;
    // 景物向右移 (+du) <=> 镜头世界坐标向西 (-d_cam_gx)；景物向下移 (+dv) <=> 镜头世界坐标向北 (+d_cam_gz)
    res.d_cam_gx = -(static_cast<double>(best.du) + sub_u) / static_cast<double>(kOrthoPpc);
    res.d_cam_gz = +(static_cast<double>(best.dv) + sub_v) / static_cast<double>(kOrthoPpc);
    res.r1 = best.r;
    res.r2 = std::max(0.0, second_r);
    res.overlap_px = best.cnt;
    return res;
}

// 仅在前后两帧正射图均有效（已彻底掩码绿/红预览光标及其膨胀边）的纯地面重叠像素上计算零位移平均像素差，
// 避免 3x3/1x1 绿框光标跳位把未移动画面的裸 ground_mad 撑高到 15..30 而绕过 ZERO_MOTION 守卫。
double compute_ortho_zero_mad(const OrthoPatch& a, const OrthoPatch& b) noexcept {
    if (a.bgr.size() != b.bgr.size() || a.mask.size() != b.mask.size() || a.mask.empty()) {
        return 255.0;
    }
    double sum_abs = 0.0;
    std::size_t valid = 0u;
    const std::size_t n = a.mask.size();
    for (std::size_t i = 0; i < n; ++i) {
        if (!a.mask[i] || !b.mask[i]) continue;
        const std::size_t p = i * 3u;
        sum_abs += std::abs(static_cast<int>(a.bgr[p + 0u]) - static_cast<int>(b.bgr[p + 0u])) +
                   std::abs(static_cast<int>(a.bgr[p + 1u]) - static_cast<int>(b.bgr[p + 1u])) +
                   std::abs(static_cast<int>(a.bgr[p + 2u]) - static_cast<int>(b.bgr[p + 2u]));
        ++valid;
    }
    if (valid < 300u) return 255.0;
    return sum_abs / static_cast<double>(valid * 3u);
}

class OrthoWorldMosaic {
public:
    void init(int min_gx, int max_gx, int min_gz, int max_gz) {
        const int cx = (min_gx + max_gx) / 2;
        const int cz = (min_gz + max_gz) / 2;
        const int cells_w = std::clamp((max_gx - min_gx + 1) + 28, 32, 96);
        const int cells_h = std::clamp((max_gz - min_gz + 1) + 28, 32, 96);
        origin_gx_ = static_cast<double>(cx - cells_w / 2);
        origin_gz_top_ = static_cast<double>(cz + cells_h / 2);
        mw_ = cells_w * kOrthoPpc;
        mh_ = cells_h * kOrthoPpc;
        bgr_.assign(static_cast<std::size_t>(mw_ * mh_ * 3), 0u);
        valid_.assign(static_cast<std::size_t>(mw_ * mh_), 0u);
        initialized_ = true;
    }

    bool ready() const noexcept { return initialized_ && mw_ > 0 && mh_ > 0; }

    // 将单帧正射图写入全局世界拼接图：
    // - 未观测过的区域（valid==0）自动补齐，实现跨超大蓝图（如 32x32 钓鱼池）的无缝扩展；
    // - 刚落砖/落印后的足迹区按 overwrite_center 覆写最新外观，使每块新砖立刻成为高精度全局地标且不涂抹周边旧地标。
    void stamp(const OrthoPatch& patch,
               double cam_gx,
               double cam_gz,
               std::optional<WorldCell> overwrite_center = std::nullopt,
               double overwrite_half_cells = 0.85) {
        if (!ready() || patch.valid_px == 0) return;
        for (int v = 0; v < kOrthoH; ++v) {
            const double wz = cam_gz + kOrthoRzMax - (static_cast<double>(v) + 0.5) / static_cast<double>(kOrthoPpc);
            const int mv = static_cast<int>(std::floor((origin_gz_top_ - wz) * static_cast<double>(kOrthoPpc)));
            if (mv < 0 || mv >= mh_) continue;
            for (int u = 0; u < kOrthoW; ++u) {
                const std::size_t si = static_cast<std::size_t>(v * kOrthoW + u);
                if (!patch.mask[si]) continue;
                const double wx = cam_gx + kOrthoRxMin + (static_cast<double>(u) + 0.5) / static_cast<double>(kOrthoPpc);
                const int mu = static_cast<int>(std::floor((wx - origin_gx_) * static_cast<double>(kOrthoPpc)));
                if (mu < 0 || mu >= mw_) continue;
                const std::size_t di = static_cast<std::size_t>(mv * mw_ + mu);
                const bool in_overwrite =
                    overwrite_center.has_value() &&
                    std::abs(wx - static_cast<double>(overwrite_center->gx)) <= overwrite_half_cells &&
                    std::abs(wz - static_cast<double>(overwrite_center->gz)) <= overwrite_half_cells;
                if (!valid_[di] || in_overwrite) {
                    bgr_[di * 3 + 0] = patch.bgr[si * 3 + 0];
                    bgr_[di * 3 + 1] = patch.bgr[si * 3 + 1];
                    bgr_[di * 3 + 2] = patch.bgr[si * 3 + 2];
                    valid_[di] = 1u;
                }
            }
        }
    }

    OrthoPatch extract_view(double est_cam_gx, double est_cam_gz) const {
        OrthoPatch out{};
        out.bgr.assign(static_cast<std::size_t>(kOrthoW * kOrthoH * 3), 0u);
        out.mask.assign(static_cast<std::size_t>(kOrthoW * kOrthoH), 0u);
        if (!ready()) return out;
        for (int v = 0; v < kOrthoH; ++v) {
            const double wz = est_cam_gz + kOrthoRzMax - (static_cast<double>(v) + 0.5) / static_cast<double>(kOrthoPpc);
            const double fmv = (origin_gz_top_ - wz) * static_cast<double>(kOrthoPpc) - 0.5;
            const int y0 = static_cast<int>(std::floor(fmv));
            const int yn = static_cast<int>(std::lround(fmv));
            if (yn < 0 || yn >= mh_) continue;
            for (int u = 0; u < kOrthoW; ++u) {
                const double wx = est_cam_gx + kOrthoRxMin + (static_cast<double>(u) + 0.5) / static_cast<double>(kOrthoPpc);
                const double fmu = (wx - origin_gx_) * static_cast<double>(kOrthoPpc) - 0.5;
                const int x0 = static_cast<int>(std::floor(fmu));
                const int xn = static_cast<int>(std::lround(fmu));
                if (xn < 0 || xn >= mw_) continue;

                const std::size_t oi = static_cast<std::size_t>(v * kOrthoW + u);
                if (x0 >= 0 && y0 >= 0 && x0 + 1 < mw_ && y0 + 1 < mh_) {
                    const std::size_t i00 = static_cast<std::size_t>(y0 * mw_ + x0);
                    const std::size_t i10 = static_cast<std::size_t>(y0 * mw_ + x0 + 1);
                    const std::size_t i01 = static_cast<std::size_t>((y0 + 1) * mw_ + x0);
                    const std::size_t i11 = static_cast<std::size_t>((y0 + 1) * mw_ + x0 + 1);
                    if (valid_[i00] && valid_[i10] && valid_[i01] && valid_[i11]) {
                        const double fx = fmu - static_cast<double>(x0);
                        const double fy = fmv - static_cast<double>(y0);
                        const double w00 = (1.0 - fx) * (1.0 - fy);
                        const double w10 = fx * (1.0 - fy);
                        const double w01 = (1.0 - fx) * fy;
                        const double w11 = fx * fy;
                        for (int c = 0; c < 3; ++c) {
                            const double val = w00 * bgr_[i00 * 3 + c] + w10 * bgr_[i10 * 3 + c] +
                                               w01 * bgr_[i01 * 3 + c] + w11 * bgr_[i11 * 3 + c];
                            out.bgr[oi * 3 + c] = static_cast<std::uint8_t>(std::clamp(std::lround(val), 0l, 255l));
                        }
                        out.mask[oi] = 1u;
                        ++out.valid_px;
                        continue;
                    }
                }
                const std::size_t ni = static_cast<std::size_t>(yn * mw_ + xn);
                if (valid_[ni]) {
                    out.bgr[oi * 3 + 0] = bgr_[ni * 3 + 0];
                    out.bgr[oi * 3 + 1] = bgr_[ni * 3 + 1];
                    out.bgr[oi * 3 + 2] = bgr_[ni * 3 + 2];
                    out.mask[oi] = 1u;
                    ++out.valid_px;
                }
            }
        }
        return out;
    }

    OrthoShiftResult relocalize(const OrthoPatch& cur,
                                double est_cam_gx,
                                double est_cam_gz,
                                int max_search_du = 24,
                                int max_search_dv = 20) const {
        if (!ready() || cur.valid_px < 900) return {};
        const OrthoPatch ref = extract_view(est_cam_gx, est_cam_gz);
        if (ref.valid_px < 900) return {};
        return correlate_ortho_patches(ref, cur, max_search_du, max_search_dv, 900);
    }

private:
    bool initialized_ = false;
    double origin_gx_ = 0.0;
    double origin_gz_top_ = 0.0;
    int mw_ = 0;
    int mh_ = 0;
    std::vector<std::uint8_t> bgr_;
    std::vector<std::uint8_t> valid_;
};

class BlueprintLiveSession {
public:
    BlueprintLiveSession(TaskContext& ctx,
                         const BlueprintBuildConfig& cfg,
                         const BlueprintBuildResult& b0_result,
                         const MobileRoadUiSpec& ui)
        : ctx_(ctx), cfg_(cfg), b0_(b0_result), ui_(ui) {}

    BlueprintLiveRunResult run() {
        BlueprintLiveRunResult res{};
        if (ctx_.frames == nullptr || ctx_.touch == nullptr) {
            res.stop_code = "missing_live_io";
            res.message = "实时画面采集或触控后端未就绪，已零触控停止";
            return res;
        }
        if (ctx_.should_stop()) {
            res.stop_code = "stopped";
            res.message = "任务在启动前已收到停止指令";
            return res;
        }

        // 1. 准备多阶段实机计划：山体升降（Elevation）+ 河流挖填（Water）+ 路面铺装（Road）。
        //    优先消费 B0 快照差分计划；无快照时仅在显式允许直铺下直接从蓝图包编译。
        ElevationBuildPlan elev_plan = b0_.elevation_plan;
        WaterBuildPlan water_plan = b0_.water_plan;
        RoadBuildPlan plan = b0_.road_plan;
        bool has_terrain_shaping = (!water_plan.runs.empty());
        int uniform_flat_level = 2;
        bool used_direct_pack_compile = false;

        // 区分纯平面路砖蓝图（如既有 2D 拼豆图：全为路砖且统一单一 buildLevel）与真正 3D 地形改造蓝图，
        // 避免把旧版默认 buildLevel=1 的平面拼豆图在 2 层高原上误挖成 1 层坑！
        if (!elev_plan.passes.empty() || !plan.runs.empty()) {
            std::set<int> road_levels;
            std::set<std::pair<int, int>> road_cell_set;
            for (const auto& r : plan.runs) {
                road_levels.insert(r.build_level);
                for (const auto& st : r.stamps) {
                    for (const auto& wc : st.covered_cells) {
                        road_cell_set.insert({wc.gx, wc.gz});
                    }
                }
            }
            bool has_non_road_elev = false;
            for (const auto& p : elev_plan.passes) {
                for (const auto& st : p.stamps) {
                    for (const auto& wc : st.covered_cells) {
                        if (road_cell_set.count({wc.gx, wc.gz}) == 0u) {
                            has_non_road_elev = true;
                        }
                    }
                }
            }
            if (has_non_road_elev || road_levels.size() >= 2u ||
                (!road_levels.empty() && *road_levels.begin() > site_baseline_level_)) {
                has_terrain_shaping = true;
            } else if (!has_terrain_shaping && !plan.runs.empty()) {
                elev_plan = ElevationBuildPlan{};
                uniform_flat_level = *road_levels.begin();
            }
        }

        if (elev_plan.passes.empty() && water_plan.runs.empty() && plan.runs.empty() &&
            b0_.snapshot_status == "MISSING_WORLD_SNAPSHOT" &&
            !cfg_.verify_island_match &&
            cfg_.conflict_policy == BlueprintConflictPolicy::SkipUnknownSafeOnly) {
            const fs::path ov_dir = resolve_overrides();
            if (auto direct = compile_direct_multi_layer_plans_from_pack(ov_dir, b0_.pack_id, site_baseline_level_);
                direct.has_value()) {
                elev_plan = std::move(direct->elevation_plan);
                water_plan = std::move(direct->water_plan);
                plan = std::move(direct->road_plan);
                has_terrain_shaping = direct->has_terrain_shaping;
                uniform_flat_level = direct->uniform_flat_level;
                used_direct_pack_compile = true;
                res.warnings.push_back("使用无快照相对视口直铺模式（已严格剔除 KEEP 保护区）");
            }
        }

        if (elev_plan.passes.empty() && water_plan.runs.empty() && plan.runs.empty()) {
            res.ok = true;
            res.stop_code = "nothing_to_build";
            res.message = "当前蓝图无可执行的地形/河流/路面施工段（可能已全部完成或被安全策略过滤）";
            return res;
        }

        res.planned_runs = elev_plan.passes.size() + water_plan.runs.size() + plan.runs.size();
        res.planned_cells = elev_plan.planned_cell_steps + water_plan.planned_cell_count + plan.planned_cell_count;

        // 2. 加载本机执行流水（5 元组幂等去重，跳过已核实格）。
        const fs::path journal_path = resolve_overrides() / "blueprints" / "execution_journal.json";
        std::vector<LiveJournalEntry> journal = load_live_execution_journal(journal_path);
        std::set<JournalKey> verified_keys;
        for (const auto& entry : journal) {
            if (entry.state == "VERIFIED") {
                verified_keys.insert(make_journal_key(entry));
            }
        }

        catalog_ = load_road_material_catalog(ctx_.resolver);
        std::set<std::string> needed_materials;
        for (const auto& run : plan.runs) {
            if (!run.material_id.empty() && run.material_id != "__CLEAR__") {
                needed_materials.insert(run.material_id);
            }
        }

        // 2.5 计算全蓝图包围盒几何中心（涵盖高程/水域/路面全部待施工格，确保纯地形或四层钓鱼池均精准寻路至几何中心）。
        int min_gx = std::numeric_limits<int>::max();
        int max_gx = std::numeric_limits<int>::min();
        int min_gz = std::numeric_limits<int>::max();
        int max_gz = std::numeric_limits<int>::min();
        auto expand_bounds = [&](WorldCell wc) {
            min_gx = std::min(min_gx, wc.gx);
            max_gx = std::max(max_gx, wc.gx);
            min_gz = std::min(min_gz, wc.gz);
            max_gz = std::max(max_gz, wc.gz);
        };
        for (const auto& pass : elev_plan.passes) {
            for (const auto& st : pass.stamps) {
                for (const auto& wc : st.covered_cells) expand_bounds(wc);
            }
        }
        for (const auto& wr : water_plan.runs) {
            for (const auto& st : wr.stamps) {
                for (const auto& wc : st.covered_cells) expand_bounds(wc);
            }
        }
        for (const auto& run_item : plan.runs) {
            for (const auto& st : run_item.stamps) {
                for (const auto& wc : st.covered_cells) expand_bounds(wc);
            }
        }
        const WorldCell blueprint_center{
            static_cast<int>(std::floor((static_cast<double>(min_gx) + static_cast<double>(max_gx)) * 0.5)),
            static_cast<int>(std::floor((static_cast<double>(min_gz) + static_cast<double>(max_gz)) * 0.5)),
        };
        res.target_anchor_cell = blueprint_center;
        WorldCell anchor_cell = blueprint_center;
        WorldCell staging_target = blueprint_center;
        std::optional<WorldCell> player_world_cell;
        bool navigated_to_world = false;
        bool use_camera_fly_mode = false;
        if (cfg_.navigate_to_target && !ctx_.should_stop()) {
            // 优先采用「先看 M 图只读确定角色位置（零步行）-> 进星球建设切层高胶囊并用左摇杆直飞目标中心
            // -> 在目标中心放 1 个物理标定物保存退出刷实时缓存 -> 重进直飞回目标中心视觉看到标定物后亚像素锁位并消掉开建」：
            // 全程零角色走路、出生在保护区中心广场也能一步直飞可建造目标区，且标定物直接建在目标中心彻底清零跨岛飞镜漂移！
            std::optional<nav::bpp::MapKey> probe_key_check;
            const auto live_cache_check = read_live_open_area_snapshot(probe_key_check);
            if (live_cache_check.has_value() && !live_cache_check->cells.empty()) {
                use_camera_fly_mode = true;
                std::vector<WorldCell> build_avoid_cells;
                for (const auto& pass : elev_plan.passes) {
                    for (const auto& st : pass.stamps) {
                        for (const auto& wc : st.covered_cells) build_avoid_cells.push_back(wc);
                    }
                }
                for (const auto& w_run : water_plan.runs) {
                    for (const auto& st : w_run.stamps) {
                        for (const auto& wc : st.covered_cells) build_avoid_cells.push_back(wc);
                    }
                }
                for (const auto& run_item : plan.runs) {
                    for (const auto& st : run_item.stamps) {
                        for (const auto& wc : st.covered_cells) build_avoid_cells.push_back(wc);
                    }
                }
                const int staging_req_level = has_terrain_shaping ? site_baseline_level_ : uniform_flat_level;
                staging_target = choose_clean_staging_cell_from_open_area(
                    blueprint_center, min_gx, max_gx, min_gz, max_gz,
                    live_cache_check->cells, live_cache_check->nvdb_heights,
                    staging_req_level, build_avoid_cells);
                // 若当前不在星球建设内（或无有效同地视口缓存），先只读看一次 M 图拿到角色世界坐标（不走一步！）
                const fs::path anchor_cache_path = resolve_overrides() / "blueprints" / "live_viewport_anchor.json";
                bool can_reuse_in_build = false;
                if (auto f_chk = capture_norm(); f_chk.has_value() && is_in_road_mode(f_chk->view())) {
                    if (const auto cached_anchor = load_viewport_anchor_cache(anchor_cache_path); cached_anchor.has_value()) {
                        const std::int64_t age_ms = std::abs(now_epoch_ms() - cached_anchor->updated_at_ms);
                        const bool island_ok = cfg_.island_id.empty() || cached_anchor->island_id.empty() ||
                                               cfg_.island_id == cached_anchor->island_id;
                        if (island_ok && age_ms <= 15LL * 60LL * 1000LL) {
                            can_reuse_in_build = true;
                        }
                    }
                }
                if (!can_reuse_in_build) {
                    WorldCell pwc{};
                    if (probe_player_world_position_readonly(blueprint_center, pwc, res)) {
                        player_world_cell = pwc;
                        ctx_.emit_log("【蓝图实机建设】已看地图确定角色位置 world=(" +
                                      std::to_string(pwc.gx) + "," + std::to_string(pwc.gz) +
                                      ")（免角色徒步），准备进星球建设用左摇杆直飞目标标定点 (" +
                                      std::to_string(staging_target.gx) + "," + std::to_string(staging_target.gz) + ")！");
                    } else if (cfg_.require_map_navigation) {
                        return res;
                    }
                }
            } else {
                if (!navigate_to_world_anchor_if_needed(blueprint_center, anchor_cell, navigated_to_world, res)) {
                    return res;
                }
            }
        }
        // 若地图导航探测出真实建造点地基基准层与默认值 2 不同，以实测地基高程重编山体升降趟次
        if (used_direct_pack_compile && has_terrain_shaping && site_baseline_level_ != 2) {
            if (auto recompiled = compile_direct_multi_layer_plans_from_pack(
                    resolve_overrides(), b0_.pack_id, site_baseline_level_);
                recompiled.has_value()) {
                elev_plan = std::move(recompiled->elevation_plan);
                water_plan = std::move(recompiled->water_plan);
                plan = std::move(recompiled->road_plan);
                res.planned_runs = elev_plan.passes.size() + water_plan.runs.size() + plan.runs.size();
                res.planned_cells = elev_plan.planned_cell_steps + water_plan.planned_cell_count + plan.planned_cell_count;
            }
        }

        // 3. 移动端实机视觉门禁：确认处于或能进入「星球建设 -> 路面」模式（不移动角色，直接进入建设俯视镜头）。
        ctx_.emit_log("【蓝图实机建设】开始 B1/B3 移动端视觉校验与基础标定准备…");
        if (!ensure_road_mode_ready(res)) {
            return res;
        }
        active_top_tab_ = PlanetTopTab::Road;
        const int target_capsule_level = has_terrain_shaping ? site_baseline_level_ : uniform_flat_level;
        int detected_capsule_level = site_baseline_level_;
        if (auto cap_f = capture_norm(); cap_f.has_value()) {
            if (const auto cap_lv = read_active_layer_capsule(cap_f->view()); cap_lv.has_value()) {
                detected_capsule_level = *cap_lv;
                ctx_.emit_log("【蓝图实机建设】检测到入口右侧层高胶囊=" +
                              std::to_string(detected_capsule_level) + "层（目标地基基线=" +
                              std::to_string(target_capsule_level) + "层）");
            }
        }
        const int entry_capsule_level = detected_capsule_level;

        // 4. 确保切到「路面」子页签与「铺设道路」工具，且先置 1 格做网格步距标定。
        if (!ensure_pave_tool_ready(res)) {
            return res;
        }
        if (!switch_brush_size(1, res)) {
            res.stop_code = "brush_calib_failed";
            res.message = "无法切换到 1 格笔刷完成网格标定，已停止施工";
            return res;
        }

        // 5. 动态材质发现（仅当蓝图包含路面铺装时扫描所需材质；纯地形/河流蓝图跳过材质扫描）。
        if (!needed_materials.empty()) {
            if (!discover_required_materials(needed_materials, res)) {
                res.stop_code = "no_unlocked_materials_matched";
                res.message = "底部材质栏未识别到蓝图所需的任何已解锁路砖，请先在蓝图编辑器执行「未解锁自动映射」";
                return res;
            }
        }

        // 5.5 零步行左摇杆直飞目标标定点（仅当已知角色位置且尚未复用建设视口锚点时）：
        //     先切右侧层高胶囊到目标基线层，再按 (staging_target - player_world_cell) 直接用左摇杆飞离出生点（哪怕在广场/悬崖/水边），
        //     飞抵目标区上方后再标定 3x3 透视 H 并在目标中心放置物理标定物！
        std::vector<std::tuple<double, double, int>> coarse_flight_hops;
        const fs::path pre_anchor_cache_path = resolve_overrides() / "blueprints" / "live_viewport_anchor.json";
        bool reused_cached_viewport = false;
        if (use_camera_fly_mode && !player_world_cell.has_value()) {
            if (const auto cached_anchor = load_viewport_anchor_cache(pre_anchor_cache_path); cached_anchor.has_value()) {
                const std::int64_t age_ms = std::abs(now_epoch_ms() - cached_anchor->updated_at_ms);
                const bool island_ok = cfg_.island_id.empty() || cached_anchor->island_id.empty() ||
                                       cfg_.island_id == cached_anchor->island_id;
                if (island_ok && age_ms <= 15LL * 60LL * 1000LL) {
                    anchor_cell = cached_anchor->center_cell;
                    reused_cached_viewport = true;
                    reused_viewport_anchor_ = true;
                    navigated_to_world = true;
                    ctx_.emit_log("【蓝图实机建设】复用当前建设视口缓存中心 (" + std::to_string(anchor_cell.gx) + "," +
                                  std::to_string(anchor_cell.gz) + ")，免退出直接衔接施工…");
                }
            }
        }
        if (use_camera_fly_mode && !reused_cached_viewport && !ctx_.should_stop()) {
            if (detected_capsule_level != target_capsule_level) {
                if (switch_layer_capsule(detected_capsule_level, target_capsule_level)) {
                    detected_capsule_level = target_capsule_level;
                    ctx_.emit_log("【蓝图实机建设】起飞前已将右侧层高胶囊切换至 " +
                                  std::to_string(target_capsule_level) + "层，与目标地基基线对齐！");
                } else {
                    ctx_.emit_level_log(
                        common::LogLevel::Warn,
                        "【蓝图实机建设】起飞前右侧层高胶囊未能从 " + std::to_string(detected_capsule_level) +
                            "层切换至 " + std::to_string(target_capsule_level) + "层，将在飞抵后再校验！");
                }
            }
            if (player_world_cell.has_value()) {
                load_pan_joystick_calib_if_present();
                const double fly_dist = std::hypot(
                    static_cast<double>(staging_target.gx - player_world_cell->gx),
                    static_cast<double>(staging_target.gz - player_world_cell->gz));
                if (fly_dist > 1.5) {
                    ctx_.emit_log("【蓝图实机建设】左摇杆直接飞镜前往目标区标定点 (" +
                                  std::to_string(staging_target.gx) + "," + std::to_string(staging_target.gz) +
                                  ")（起点=(" + std::to_string(player_world_cell->gx) + "," +
                                  std::to_string(player_world_cell->gz) + ")，直线 " +
                                  std::to_string(static_cast<int>(std::lround(fly_dist))) + " 格）…");
                    fly_camera_coarse_to_target(
                        static_cast<double>(player_world_cell->gx),
                        static_cast<double>(player_world_cell->gz),
                        static_cast<double>(staging_target.gx),
                        static_cast<double>(staging_target.gz),
                        coarse_flight_hops, res);
                }
                anchor_cell = staging_target;
            }
        }

        // 6. 视口单格步距与 3x3 透视单应性标定（已在目标可建区上方拟合精确 H，若落点恰在局部水/坑上自动微调 1 跳）。
        bool calib_ok = calibrate_viewport(anchor_cell, navigated_to_world || use_camera_fly_mode, res);
        if (!calib_ok && use_camera_fly_mode && !ctx_.should_stop()) {
            const std::array<std::pair<double, double>, 4> nudge_dirs = {{
                {1.0, 0.0}, {0.0, -1.0}, {-1.0, 0.0}, {0.0, 1.0}
            }};
            for (const auto& [ux, uy] : nudge_dirs) {
                if (calib_ok || ctx_.should_stop()) break;
                for (int hop = 0; hop < 3 && !calib_ok && !ctx_.should_stop(); ++hop) {
                    if (!hold_pan_joystick(ux, uy, 600)) break;
                    coarse_flight_hops.emplace_back(ux, uy, 600);
                    calib_ok = calibrate_viewport(anchor_cell, true, res);
                }
            }
        }
        if (!calib_ok) {
            res.stop_code = "viewport_calibration_failed";
            res.message = "未能标定移动端地面网格尺寸（请确保目标建造区存在可铺平地），已安全拦截落砖";
            return res;
        }
        // 标定 H 后立刻复核右侧真实层高胶囊（防止起飞前瞬态丢触导致基准层仍停在入口层！）
        if (use_camera_fly_mode && !ctx_.should_stop()) {
            if (auto cap_chk = capture_norm(); cap_chk.has_value()) {
                if (const auto live_cap = read_active_layer_capsule(cap_chk->view()); live_cap.has_value()) {
                    detected_capsule_level = *live_cap;
                    if (detected_capsule_level != target_capsule_level &&
                        switch_layer_capsule(detected_capsule_level, target_capsule_level)) {
                        detected_capsule_level = target_capsule_level;
                        ctx_.emit_log("【蓝图实机建设】飞抵目标区后已补切右侧层高胶囊至 " +
                                      std::to_string(target_capsule_level) + "层！");
                    }
                }
            }
        }
        calib_.reference_build_level = has_terrain_shaping ? detected_capsule_level : uniform_flat_level;
        calib_.elevation_parallax_y_px_per_level = ui_.elevation_parallax_y_px_per_level;
        calib_.elevation_parallax_x_scale_per_level = ui_.elevation_parallax_x_scale_per_level;
        res.calibration_passed = true;

        // 6.2 在目标区放置物理标定物 -> 保存并留存正射指纹 -> 退出读取实时 OpenArea/NVDB 反推 0.000 格绝对坐标
        //     -> 重进星球建设沿左摇杆飞回并视觉看到标定物完成亚像素锁位 -> 保留标定物直接以它为中心开始搭建，
        //     待全部其他区域建完后才在收尾阶段清除临时标定物！
        std::optional<WorldCell> deferred_landmark_to_clear;
        std::optional<OrthoPatch> deferred_landmark_ortho;
        std::pair<double, double> deferred_landmark_cam{0.0, 0.0};
        int deferred_landmark_raised_level = calib_.reference_build_level + 1;
        if (use_camera_fly_mode && !reused_cached_viewport && !ctx_.should_stop()) {
            const bool locked = localize_camera_via_physical_landmark(
                anchor_cell, /*global_mode=*/!player_world_cell.has_value(), res,
                coarse_flight_hops, entry_capsule_level, target_capsule_level,
                player_world_cell.has_value() ? std::optional<WorldCell>{staging_target} : std::nullopt,
                &deferred_landmark_to_clear, &deferred_landmark_ortho, &deferred_landmark_cam);
            if (locked) {
                navigated_to_world = true;
                if (auto cap_post = capture_norm(); cap_post.has_value()) {
                    if (const auto live_cap = read_active_layer_capsule(cap_post->view()); live_cap.has_value()) {
                        detected_capsule_level = *live_cap;
                        if (has_terrain_shaping) {
                            calib_.reference_build_level = detected_capsule_level;
                        }
                    }
                }
                deferred_landmark_raised_level = calib_.reference_build_level + 1;
            } else if (cfg_.require_map_navigation) {
                res.stop_code = "center_landmark_calibration_failed";
                res.message = "目标中心物理标定物未能视觉锁定或解析坐标，已安全拦截避免错位施工";
                return res;
            }
            if (locked && !ctx_.should_stop()) {
                load_pan_joystick_calib_if_present();
                const double fly_dist = std::hypot(
                    static_cast<double>(blueprint_center.gx) - calib_.cam_anchor_gx,
                    static_cast<double>(blueprint_center.gz) - calib_.cam_anchor_gz);
                if (fly_dist > 1.5) {
                    ctx_.emit_log("【蓝图实机建设】已视觉锁定目标标定物（保留至全部完工后清除），以标定物为基准移镜至蓝图中心 (" +
                                  std::to_string(blueprint_center.gx) + "," + std::to_string(blueprint_center.gz) +
                                  ")（当前=(" + std::to_string(calib_.cam_anchor_gx).substr(0, 6) + "," +
                                  std::to_string(calib_.cam_anchor_gz).substr(0, 6) + ")）…");
                    (void)ensure_cell_in_safe_viewport(
                        blueprint_center, 1, res, /*allow_ground_resnap=*/false, calib_.reference_build_level,
                        /*is_vertex_grid=*/false, /*max_pan_iters=*/60);
                }
                res.navigated_to_target = true;
                res.arrived_world_cell = WorldCell{
                    static_cast<int>(std::lround(calib_.cam_anchor_gx)),
                    static_cast<int>(std::lround(calib_.cam_anchor_gz)),
                };
                res.arrival_error_tiles = std::hypot(
                    static_cast<double>(blueprint_center.gx) - calib_.cam_anchor_gx,
                    static_cast<double>(blueprint_center.gz) - calib_.cam_anchor_gz);
            }
        } else if (use_camera_fly_mode && reused_cached_viewport && !ctx_.should_stop()) {
            load_pan_joystick_calib_if_present();
            const double fly_dist = std::hypot(
                static_cast<double>(blueprint_center.gx) - calib_.cam_anchor_gx,
                static_cast<double>(blueprint_center.gz) - calib_.cam_anchor_gz);
            if (fly_dist > 1.5) {
                (void)ensure_cell_in_safe_viewport(
                    blueprint_center, 1, res, /*allow_ground_resnap=*/false, calib_.reference_build_level,
                    /*is_vertex_grid=*/false, /*max_pan_iters=*/120);
            }
            res.navigated_to_target = true;
            res.arrived_world_cell = WorldCell{
                static_cast<int>(std::lround(calib_.cam_anchor_gx)),
                static_cast<int>(std::lround(calib_.cam_anchor_gz)),
            };
        } else if (has_terrain_shaping && navigated_to_world && !reused_viewport_anchor_ && !ctx_.should_stop()) {
            (void)localize_camera_via_physical_landmark(anchor_cell, /*global_mode=*/false, res);
        }
        // 6.5 初始化全局顶视正射拼接图（Zero-Drift SLAM 基准）：捕获标定后的首帧地标，彻底锁死世界坐标零累积漂移
        mosaic_.init(min_gx, max_gx, min_gz, max_gz);
        if (auto init_f = capture_norm(); init_f.has_value()) {
            mosaic_.stamp(warp_frame_to_ortho(init_f->view(), calib_), calib_.cam_anchor_gx, calib_.cam_anchor_gz);
        }
        load_pan_joystick_calib_if_present();
        res.calibration = calib_;
        ctx_.emit_log("【蓝图实机建设】移动端 B1/B3 标定通过：单格 " +
                      std::to_string(static_cast<int>(std::lround(calib_.cell_w_px))) + "x" +
                      std::to_string(static_cast<int>(std::lround(calib_.cell_h_px))) + "px，基准=" +
                      std::to_string(calib_.reference_build_level) + "层，已发现材质 " +
                      std::to_string(slot_cache_.size()) + " 种" +
                      (calib_.has_homography
                           ? ("，3x3 透视 H 已拟合(RMS=" +
                              std::to_string(calib_.homography_rms_px).substr(0, 4) + "px)")
                           : "，线性近似模式") +
                      (calib_.pan_joystick_calibrated
                           ? ("，左摇杆 X=" + std::to_string(static_cast<int>(std::lround(calib_.pan_px_per_sec_x))) +
                              "px/s (" + std::to_string(calib_.pan_cells_per_sec_x()).substr(0, 4) + "格/s) Y=" +
                              std::to_string(static_cast<int>(std::lround(calib_.pan_px_per_sec_y))) + "px/s (" +
                              std::to_string(calib_.pan_cells_per_sec_y()).substr(0, 4) + "格/s)")
                           : "，左摇杆待首移前就地标定"));

        const std::size_t max_cells_this_session =
            (cfg_.max_cells_per_session > 0)
                ? static_cast<std::size_t>(cfg_.max_cells_per_session)
                : (static_cast<std::size_t>(std::max(1, cfg_.batch_limit)) * 9u);
        std::size_t dirty_since_save = 0u;
        bool journal_dirty = false;
        auto total_applied_cells = [&]() noexcept -> std::size_t {
            return res.elevation_steps_applied + res.water_cells_applied + res.verified_cells;
        };

        // 7. 中心基准七阶段零遮挡有序施工（先中心凹坑与池底，再外围护城河，再从北往南蛇形抬升围堰与高层瀑布，最后顺时针铺装围堰路砖与白线）：
        //    阶段 1（山体 `-` 下挖低层，严格以建筑中心由内向外径向扩展）
        //    -> 阶段 2（凹坑低层路面 `<基准层`，紧随下挖由中心向外铺完池底，抢在 3 层高墙升起前零遮挡完成核心区！）
        //    -> 阶段 3（低/平层河流 `<=基准层`，蛇形分带挖完外围平层护城河，抢在 3 层高墙升起前无遮挡施工！）
        //    -> 阶段 4（山体 `+` 抬升高台，严格从北往南 Painter's Order 逐带蛇形抬升，先 2->3 层再 3->4 层，杜绝叠塔与跨图乱跳！）
        //    -> 阶段 5（高层瀑布河流 `>基准层`，蛇形分带施工）
        //    -> 阶段 6（高台围堰路面 `>=基准层`，顺时针连续绕圈铺装）-> 阶段 7（印花 -> 绿茵场 有向白线印花）
        const bool has_lower_elev = std::any_of(
            elev_plan.passes.begin(), elev_plan.passes.end(), [](const TerrainStepPass& p) { return p.step_delta < 0; });
        const bool has_raise_elev = std::any_of(
            elev_plan.passes.begin(), elev_plan.passes.end(), [](const TerrainStepPass& p) { return p.step_delta > 0; });
        const bool has_low_flat_water = std::any_of(
            water_plan.runs.begin(), water_plan.runs.end(),
            [&](const WaterBuildRun& r) { return r.build_level <= calib_.reference_build_level; });
        const bool has_elevated_water = std::any_of(
            water_plan.runs.begin(), water_plan.runs.end(),
            [&](const WaterBuildRun& r) { return r.build_level > calib_.reference_build_level; });
        const bool has_lower_roads = has_terrain_shaping && std::any_of(
            plan.runs.begin(), plan.runs.end(),
            [&](const RoadBuildRun& r) { return r.material_id != "__CLEAR__" && r.build_level <= calib_.reference_build_level; });
        const bool has_upper_roads = std::any_of(
            plan.runs.begin(), plan.runs.end(),
            [&](const RoadBuildRun& r) { return !has_terrain_shaping || r.material_id == "__CLEAR__" || r.build_level > calib_.reference_build_level; });

        if (has_lower_elev && !ctx_.should_stop() && total_applied_cells() < max_cells_this_session) {
            execute_elevation_passes(elev_plan, /*lowering_only=*/true, blueprint_center, max_cells_this_session,
                                     journal, verified_keys, journal_dirty, journal_path, dirty_since_save, res);
        }
        if (has_lower_roads && !ctx_.should_stop() && total_applied_cells() < max_cells_this_session) {
            execute_road_runs_subset(plan, /*lowered_only=*/true, has_terrain_shaping, blueprint_center,
                                     max_cells_this_session, journal, verified_keys, journal_dirty, journal_path,
                                     dirty_since_save, res);
        }
        if (has_low_flat_water && !ctx_.should_stop() && total_applied_cells() < max_cells_this_session) {
            execute_water_plan(water_plan, /*elevated_only=*/false, max_cells_this_session,
                               journal, verified_keys, journal_dirty, journal_path, dirty_since_save, res);
        }
        if (has_raise_elev && !ctx_.should_stop() && total_applied_cells() < max_cells_this_session) {
            execute_elevation_passes(elev_plan, /*lowering_only=*/false, blueprint_center, max_cells_this_session,
                                     journal, verified_keys, journal_dirty, journal_path, dirty_since_save, res);
        }
        if (has_elevated_water && !ctx_.should_stop() && total_applied_cells() < max_cells_this_session) {
            execute_water_plan(water_plan, /*elevated_only=*/true, max_cells_this_session,
                               journal, verified_keys, journal_dirty, journal_path, dirty_since_save, res);
        }
        if (has_upper_roads && !ctx_.should_stop() && total_applied_cells() < max_cells_this_session) {
            execute_road_runs_subset(plan, /*lowered_only=*/false, has_terrain_shaping, blueprint_center,
                                     max_cells_this_session, journal, verified_keys, journal_dirty, journal_path,
                                     dirty_since_save, res);
        }

        std::vector<const RoadBuildRun*> pending_stamp_runs;
        for (const auto& run : plan.runs) {
            if (!run.stamp_id.empty()) {
                pending_stamp_runs.push_back(&run);
            }
        }
        std::set<std::pair<int, int>> blocked_world_cells;
        for (const auto& entry : journal) {
            if (entry.blueprint_id == b0_.blueprint_id && entry.revision == b0_.revision &&
                entry.state == "BLOCKED") {
                blocked_world_cells.insert({entry.gx, entry.gz});
            }
        }
        // 阶段 F：若包含有向白线印花（stamp_id 非空），确保位于「路面」顶栏后切入「印花 -> 绿茵场」覆印。
        if (!pending_stamp_runs.empty() && !ctx_.should_stop()) {
            if (active_top_tab_ == PlanetTopTab::Road || switch_planet_top_tab(PlanetTopTab::Road, res)) {
                execute_white_line_stamp_runs(pending_stamp_runs, blocked_world_cells, res, dirty_since_save);
            }
        }

        // 收尾：全部施工完成后，最后再回到中心物理标定物处，先匹配原正射指纹亚像素重锁再降回原高程（绝不在建造中途提前清除！）
        if (deferred_landmark_to_clear.has_value() && !ctx_.should_stop()) {
            ctx_.emit_log("【蓝图实机建设】主体施工已全部完成，正在最后清除临时物理标定物 (" +
                          std::to_string(deferred_landmark_to_clear->gx) + "," +
                          std::to_string(deferred_landmark_to_clear->gz) + ")…");
            if (switch_planet_top_tab(PlanetTopTab::Terrain, res)) {
                (void)switch_brush_size(1, res);
                (void)tap_ref(ui_.tool_clear_btn, 0.28);
                if (ensure_cell_in_safe_viewport(
                        *deferred_landmark_to_clear, 1, res, /*allow_ground_resnap=*/false,
                        deferred_landmark_raised_level, /*is_vertex_grid=*/true, /*max_pan_iters=*/40)) {
                    if (deferred_landmark_ortho.has_value()) {
                        if (auto f_clr = capture_norm(); f_clr.has_value()) {
                            const OrthoPatch cur_ortho = warp_frame_to_ortho(f_clr->view(), calib_);
                            const OrthoShiftResult om = correlate_ortho_patches(*deferred_landmark_ortho, cur_ortho, 45, 36);
                            if (om.valid && om.r1 >= 0.50) {
                                calib_.cam_anchor_gx = deferred_landmark_cam.first + om.d_cam_gx;
                                calib_.cam_anchor_gz = deferred_landmark_cam.second + om.d_cam_gz;
                                ctx_.emit_log("【蓝图实机建设】清标定物前视觉重锁成功(r1=" +
                                              std::to_string(om.r1).substr(0, 5) + ")，精准消去临时标定物…");
                            }
                        }
                    }
                    const Point clear_pt = calib_.world_vertex_to_screen_at_level(
                        *deferred_landmark_to_clear, deferred_landmark_raised_level);
                    (void)tap_ref(clear_pt, 0.35);
                    ++dirty_since_save;
                }
            }
        }

        // 收尾：若曾切换至山体/河流页签，收尾前统一回到「路面」页签保持下次锚点复用语义一致，并保存与落盘流水
        if (dirty_since_save > 0u) {
            (void)commit_in_game_save(res);
            dirty_since_save = 0u;
        }
        if (active_top_tab_ != PlanetTopTab::Road && !ctx_.should_stop()) {
            (void)switch_planet_top_tab(PlanetTopTab::Road, res);
        }
        if (journal_dirty) {
            (void)save_live_execution_journal_atomic(journal_path, journal);
        }
        res.calibration = calib_;

        const fs::path anchor_cache_path = resolve_overrides() / "blueprints" / "live_viewport_anchor.json";
        if (res.stop_code.empty()) {
            const std::size_t applied_all = total_applied_cells();
            res.ok = (applied_all > 0u || res.skipped_journal_cells >= res.planned_cells);
            res.stop_code = res.ok ? "live_batch_completed" : "live_batch_no_progress";
            res.message = res.ok
                              ? ("移动端自动建设本批完成：地形 " + std::to_string(res.elevation_steps_applied) +
                                 " 格步，河流 " + std::to_string(res.water_cells_applied) +
                                 " 格，路面 " + std::to_string(res.verified_cells) +
                                 " 格，白线 " + std::to_string(res.stamped_cells) +
                                 " 格，断点跳过 " + std::to_string(res.skipped_journal_cells) +
                                 " 格，阻挡 " + std::to_string(res.blocked_cells) + " 格")
                              : "未产生任何有效施工落点（目标均被障碍阻挡或材质未解锁）";
            // 若本次经定点导航或已复用定点锚点完成铺装且仍停留在建设视口内，记录当前屏幕中心 (640, 270)
            // 对应的精确世界格，供紧随其后的同地一键换材重铺/断点续铺零抖动复用（目标移远或离场则自动失效重走 M 图寻路）。
            if (res.ok && (navigated_to_world || reused_viewport_anchor_) && calib_.calibrated) {
                WorldCell final_center_wc{};
                if (calib_.has_homography) {
                    if (const auto rel = calib_.screen_to_world_rel(640.0, 270.0); rel.has_value()) {
                        final_center_wc = WorldCell{
                            static_cast<int>(std::lround(calib_.cam_anchor_gx + rel->first)),
                            static_cast<int>(std::lround(calib_.cam_anchor_gz + rel->second)),
                        };
                    } else {
                        final_center_wc = WorldCell{
                            static_cast<int>(std::lround(calib_.cam_anchor_gx)),
                            static_cast<int>(std::lround(calib_.cam_anchor_gz)),
                        };
                    }
                } else {
                    const double dx_cells = (640.0 - calib_.anchor_px_x) / std::max(10.0, calib_.cell_w_px);
                    const double dy_cells = (270.0 - calib_.anchor_px_y) / std::max(10.0, calib_.cell_h_px);
                    final_center_wc = WorldCell{
                        calib_.anchor_cell.gx + static_cast<int>(std::lround(dx_cells)),
                        calib_.anchor_cell.gz - static_cast<int>(std::lround(dy_cells)),
                    };
                }
                save_viewport_anchor_cache(anchor_cache_path, active_island_id_, final_center_wc);
            }
        }
        return res;
    }

private:
    fs::path resolve_overrides() const {
        if (!cfg_.overrides_dir.empty()) return cfg_.overrides_dir;
        if (ctx_.resolver != nullptr && !ctx_.resolver->overrides_root().empty()) {
            return ctx_.resolver->overrides_root();
        }
        return {};
    }

    fs::path resolve_pi_root_for_nav() const {
        if (!cfg_.overrides_dir.empty()) {
            return cfg_.overrides_dir.parent_path();
        }
        return nav::resolve_pi_root(ctx_);
    }

    void load_island_world_grid_bounds(const nav::NavSession& nav,
                                       int& out_gx_min,
                                       int& out_gz_min,
                                       int& out_w,
                                       int& out_h) const {
        out_gx_min = nav::bpp::kWorldGridGxMin;
        out_gz_min = nav::bpp::kWorldGridGzMin;
        out_w = nav.grid().width();
        out_h = nav.grid().height();
        if (const auto* tz = nav.terrain_zones(); tz != nullptr) {
            out_gx_min = tz->grid_gx_min;
            out_gz_min = tz->grid_gz_min;
            out_w = tz->width;
            out_h = tz->height;
            return;
        }
        const fs::path bpp_path = nav.island_dir() / "bpp_terrain.json";
        std::error_code ec;
        if (!fs::is_regular_file(bpp_path, ec) || ec) return;
        std::ifstream ifs(bpp_path, std::ios::binary);
        if (!ifs.is_open()) return;
        std::string raw((std::istreambuf_iterator<char>(ifs)), std::istreambuf_iterator<char>());
        const auto parsed = parse_json(raw);
        if (!parsed.ok() || !parsed.value.is_object()) return;
        const auto& obj = parsed.value;
        if (const auto* v = obj.find("grid_gx_min"); v && v->is_number()) out_gx_min = v->as_int(out_gx_min);
        if (const auto* v = obj.find("grid_gz_min"); v && v->is_number()) out_gz_min = v->as_int(out_gz_min);
        if (const auto* v = obj.find("cols"); v && v->is_number() && v->as_int() > 0) out_w = v->as_int(out_w);
        if (const auto* v = obj.find("rows"); v && v->is_number() && v->as_int() > 0) out_h = v->as_int(out_h);
    }

    std::optional<nav::TileCoord> find_nearest_walkable_tile(const nav::WeightedTraversableGrid& grid,
                                                             nav::TileCoord goal,
                                                             int max_radius = 6) const {
        if (grid.is_walkable(goal.gx, goal.gy)) {
            return goal;
        }
        const std::uint8_t goal_elev = grid.has_elevation() ? grid.elevation_at(goal.gx, goal.gy) : 0u;
        std::optional<nav::TileCoord> best;
        double best_score = 1e18;
        for (int rad = 1; rad <= max_radius; ++rad) {
            for (int dy = -rad; dy <= rad; ++dy) {
                for (int dx = -rad; dx <= rad; ++dx) {
                    if (std::max(std::abs(dx), std::abs(dy)) != rad) continue;
                    const int cx = goal.gx + dx;
                    const int cy = goal.gy + dy;
                    if (!grid.is_walkable(cx, cy)) continue;
                    const double elev_pen = (grid.has_elevation() && grid.elevation_at(cx, cy) != goal_elev) ? 3.0 : 0.0;
                    const double score = std::hypot(static_cast<double>(dx), static_cast<double>(dy)) + elev_pen;
                    if (score < best_score) {
                        best_score = score;
                        best = nav::TileCoord{cx, cy};
                    }
                }
            }
            if (best.has_value()) return best;
        }
        return std::nullopt;
    }

    void ensure_main_world_for_navigation(BlueprintLiveRunResult& res) {
        auto frame = capture_norm();
        if (!frame) return;
        if (!is_in_road_mode(frame->view()) && !is_in_planet_build_hub(frame->view())) {
            return;
        }
        ctx_.emit_log("【蓝图实机建设】当前处于星球建设模式，先保存并退回主世界以执行地图定点寻路…");
        if (is_right_action_button_lit(frame->view(), ui_.save_btn, ui_.right_btn_radius)) {
            (void)commit_in_game_save(res);
            sleep_s(0.45);
        }
        (void)tap_ref(ui_.top_exit_btn, 0.55);
        res.zero_touch_guaranteed = false;
        for (int poll = 0; poll < 10 && !ctx_.should_stop(); ++poll) {
            auto f = capture_norm();
            if (f && !is_in_road_mode(f->view()) && !is_in_planet_build_hub(f->view())) {
                sleep_s(0.35);
                return;
            }
            sleep_s(0.45);
        }
    }

    struct ViewportAnchorCache {
        std::string island_id;
        WorldCell center_cell{};
        std::int64_t updated_at_ms = 0;
    };

    std::optional<ViewportAnchorCache> load_viewport_anchor_cache(const fs::path& path) const {
        if (path.empty()) return std::nullopt;
        std::error_code ec;
        if (!fs::is_regular_file(path, ec) || ec) return std::nullopt;
        std::ifstream ifs(path, std::ios::binary);
        if (!ifs.is_open()) return std::nullopt;
        std::string raw((std::istreambuf_iterator<char>(ifs)), std::istreambuf_iterator<char>());
        const auto parsed = parse_json(raw);
        if (!parsed.ok() || !parsed.value.is_object()) return std::nullopt;
        const auto& obj = parsed.value;
        ViewportAnchorCache out{};
        if (const auto* v = obj.find("islandId"); v && v->is_string()) out.island_id = v->as_string();
        if (const auto* v = obj.find("gx"); v && v->is_number()) out.center_cell.gx = v->as_int();
        else return std::nullopt;
        if (const auto* v = obj.find("gz"); v && v->is_number()) out.center_cell.gz = v->as_int();
        else return std::nullopt;
        if (const auto* v = obj.find("updatedAtMs"); v && v->is_number()) out.updated_at_ms = v->as_int64();
        return out;
    }

    void save_viewport_anchor_cache(const fs::path& path,
                                    const std::string& island_id,
                                    WorldCell center_cell) const {
        if (path.empty()) return;
        std::error_code ec;
        fs::create_directories(path.parent_path(), ec);
        if (ec) return;
        JsonValue obj = JsonValue::object();
        obj.set("schemaVersion", 1);
        obj.set("islandId", island_id);
        obj.set("gx", center_cell.gx);
        obj.set("gz", center_cell.gz);
        obj.set("updatedAtMs", now_epoch_ms());
        const fs::path tmp = path.string() + ".tmp";
        {
            std::ofstream ofs(tmp, std::ios::binary | std::ios::trunc);
            if (!ofs.is_open()) return;
            const std::string dump = obj.dump() + "\n";
            ofs.write(dump.data(), static_cast<std::streamsize>(dump.size()));
            if (!ofs.good()) return;
        }
        fs::rename(tmp, path, ec);
        if (ec) {
            fs::remove(path, ec);
            ec.clear();
            fs::rename(tmp, path, ec);
        }
    }

    // 只读看一次 M 地图读取当前角色世界坐标 (player_gx, player_gz)，严禁走动一步！
    bool probe_player_world_position_readonly(WorldCell target_center,
                                              WorldCell& out_player_wc,
                                              BlueprintLiveRunResult& res) {
        const fs::path pi_root = resolve_pi_root_for_nav();
        if (pi_root.empty() || ctx_.mapper == nullptr || ctx_.clock == nullptr) {
            return false;
        }
        ensure_main_world_for_navigation(res);
        if (ctx_.should_stop()) {
            res.stop_code = "stopped";
            res.message = "看地图定位期间收到停止信号";
            return false;
        }
        nav::NavSession nav;
        nav::NavSessionOptions nav_opt{};
        nav_opt.use_cached_map = true;
        nav_opt.island_id = cfg_.island_id;
        nav_opt.pi_root = pi_root;
        nav_opt.allow_initial_map_open = true;
        nav_opt.auto_jump_on_prompt = false;
        const bool attached = nav.try_attach(ctx_, "auto_navigate", nav_opt);
        nav::NavIdleGuard idle_guard{&nav, &ctx_};
        res.zero_touch_guaranteed = false;
        if (!attached) {
            if (cfg_.require_map_navigation) {
                res.stop_code = "map_navigation_attach_failed";
                res.message = "未能挂载本地缓存岛屿地图读取角色位置，已安全拦截";
            }
            return false;
        }
        int gx_min = nav::bpp::kWorldGridGxMin;
        int gz_min = nav::bpp::kWorldGridGzMin;
        int grid_w = nav.grid().width();
        int grid_h = nav.grid().height();
        load_island_world_grid_bounds(nav, gx_min, gz_min, grid_w, grid_h);
        const Point goal_pt = world_cell_to_nav_grid_tile(target_center, gx_min, gz_min, grid_h);
        if (goal_pt.x < 0 || goal_pt.y < 0 || goal_pt.x >= grid_w || goal_pt.y >= grid_h) {
            res.stop_code = "target_out_of_island_bounds";
            res.message = "蓝图指定坐标 world=(" + std::to_string(target_center.gx) + "," +
                          std::to_string(target_center.gz) + ") 超出当前岛屿缓存地图范围，已安全拦截";
            return false;
        }
        const nav::Pose2D p = nav.pose();
        out_player_wc = nav_grid_pos_to_world_cell(p.x, p.y, gx_min, gz_min, grid_h);
        active_island_id_ = nav.island_id();
        sleep_s(0.35);
        return true;
    }

    // 标定 H 之前的左摇杆粗飞镜：利用已持久化摇杆格速（cellWPx/cellHPx + 长按稳态修正）按独立轴时间 (tx, tz)
    // 精准从角色出生点直飞目标区上方（无视保护区广场/水域/悬崖，避免 +15% 长按过冲飞出海岸黄线）。
    void fly_camera_coarse_to_target(double from_gx,
                                     double from_gz,
                                     double to_gx,
                                     double to_gz,
                                     std::vector<std::tuple<double, double, int>>& out_hops,
                                     BlueprintLiveRunResult& res) {
        const double cell_w = (calib_.cell_w_px >= 40.0) ? calib_.cell_w_px : 74.0;
        const double cell_h = (calib_.cell_h_px >= 35.0) ? calib_.cell_h_px : 60.0;
        // 长按 500..880ms 稳态速度高于 130..310ms 短标定斜率（MuMu 5 次跨岛实测 X≈1.09x, Y≈1.22x）
        const double cps_x =
            ((calib_.pan_px_per_sec_x >= 120.0) ? (calib_.pan_px_per_sec_x / cell_w) : 3.715) * 1.09;
        const double cps_y =
            ((calib_.pan_px_per_sec_y >= 100.0) ? (calib_.pan_px_per_sec_y / cell_h) : 3.367) * 1.22;
        double rem_gx = to_gx - from_gx;
        double rem_gz = to_gz - from_gz;
        int consecutive_fail = 0;
        for (int hop = 0; hop < 36 && !ctx_.should_stop(); ++hop) {
            if (std::hypot(rem_gx, rem_gz) < 0.75) break;
            const double tx = rem_gx / cps_x;
            const double tz = rem_gz / cps_y;
            const double total_t = std::hypot(tx, tz);
            if (total_t < 0.10) break;
            const double ux = tx / total_t;
            const double uy = -tz / total_t;
            const double step_t = std::min(total_t, 0.85);
            const int hold_ms = std::clamp(static_cast<int>(std::lround(step_t * 1000.0)), 140, 880);
            if (!hold_pan_joystick(ux, uy, hold_ms)) {
                if (++consecutive_fail >= 4) break;
                sleep_s(0.18);
                continue;
            }
            consecutive_fail = 0;
            out_hops.emplace_back(ux, uy, hold_ms);
            ++res.camera_pans;
            const double used_t = static_cast<double>(hold_ms) / 1000.0;
            rem_gx -= ux * cps_x * used_t;
            rem_gz -= (-uy) * cps_y * used_t;
        }
    }

    bool navigate_to_world_anchor_if_needed(WorldCell target_center,
                                            WorldCell& out_anchor_cell,
                                            bool& out_navigated,
                                            BlueprintLiveRunResult& res) {
        out_anchor_cell = target_center;
        out_navigated = false;
        reused_viewport_anchor_ = false;
        active_island_id_ = cfg_.island_id;
        if (!cfg_.navigate_to_target) {
            return true;
        }

        // 若当前仍停留在「星球建设 -> 路面」界面，且最近 15 分钟内刚在本岛同一作业区（<=24 格，覆盖 10x8 拼豆乃至 32x32 鱼塘完工角点）
        // 完成定点定位，直接复用既有亚像素镜头锚点，避免同地一键换材/续铺时无谓退回主世界重开 M 图引发 ±1 格漂移。
        const fs::path anchor_cache_path = resolve_overrides() / "blueprints" / "live_viewport_anchor.json";
        if (const auto cached_anchor = load_viewport_anchor_cache(anchor_cache_path); cached_anchor.has_value()) {
            const std::int64_t age_ms = std::abs(now_epoch_ms() - cached_anchor->updated_at_ms);
            const bool island_ok = cfg_.island_id.empty() || cached_anchor->island_id.empty() ||
                                   cfg_.island_id == cached_anchor->island_id;
            const double dist = std::hypot(
                static_cast<double>(cached_anchor->center_cell.gx - target_center.gx),
                static_cast<double>(cached_anchor->center_cell.gz - target_center.gz));
            if (island_ok && age_ms <= 15LL * 60LL * 1000LL && dist <= 24.0) {
                if (auto cur = capture_norm(); cur && is_in_road_mode(cur->view())) {
                    out_anchor_cell = cached_anchor->center_cell;
                    out_navigated = true;
                    reused_viewport_anchor_ = true;
                    active_island_id_ = !cached_anchor->island_id.empty() ? cached_anchor->island_id : cfg_.island_id;
                    res.navigated_to_target = true;
                    res.arrived_world_cell = cached_anchor->center_cell;
                    res.arrival_error_tiles = dist;
                    ctx_.emit_log("【蓝图实机建设】当前仍位于指定建造区路面视口内（锚点=(" +
                                  std::to_string(cached_anchor->center_cell.gx) + "," +
                                  std::to_string(cached_anchor->center_cell.gz) + ")，目标=(" +
                                  std::to_string(target_center.gx) + "," +
                                  std::to_string(target_center.gz) + ")），直接复用精准镜头基准零漂移施工！");
                    return true;
                }
            }
        }

        const fs::path pi_root = resolve_pi_root_for_nav();
        const auto cached_islands = nav::list_cached_island_ids(pi_root);
        if (cached_islands.empty()) {
            if (cfg_.require_map_navigation) {
                res.stop_code = "map_navigation_unavailable";
                res.message = "未检测到本地缓存岛屿地图，无法执行指定位置寻路建造，已零触控安全拦截";
                return false;
            }
            res.warnings.push_back("未检测到本地缓存岛屿地图，回退为当前视口相对施工");
            return true;
        }

        if (ctx_.mapper == nullptr || ctx_.clock == nullptr) {
            if (cfg_.require_map_navigation) {
                res.stop_code = "map_navigation_unavailable";
                res.message = "地图寻路依赖的坐标映射或时钟未就绪，已安全拦截";
                return false;
            }
            return true;
        }

        ensure_main_world_for_navigation(res);
        if (ctx_.should_stop()) {
            res.stop_code = "stopped";
            res.message = "退回主世界准备寻路期间收到停止信号";
            return false;
        }

        nav::NavSession nav;
        nav::NavSessionOptions nav_opt{};
        nav::apply_checkpoint_density(nav::parse_map_checkpoint_density(cfg_.map_checkpoint_density), nav_opt);
        nav_opt.use_cached_map = true;
        nav_opt.island_id = cfg_.island_id;
        nav_opt.pi_root = pi_root;
        nav_opt.allow_initial_map_open = true;
        nav_opt.auto_jump_on_prompt = cfg_.auto_jump;

        const bool attached = nav.try_attach(ctx_, "auto_navigate", nav_opt);
        nav::NavIdleGuard idle_guard{&nav, &ctx_};
        res.zero_touch_guaranteed = false;
        if (!attached) {
            res.stop_code = "map_navigation_attach_failed";
            res.message = "未能挂载本地缓存岛屿地图执行定点寻路，为避免在错误位置盲目施工已安全拦截";
            return false;
        }

        int gx_min = nav::bpp::kWorldGridGxMin;
        int gz_min = nav::bpp::kWorldGridGzMin;
        int grid_w = nav.grid().width();
        int grid_h = nav.grid().height();
        load_island_world_grid_bounds(nav, gx_min, gz_min, grid_w, grid_h);

        const Point goal_pt = world_cell_to_nav_grid_tile(target_center, gx_min, gz_min, grid_h);
        if (goal_pt.x < 0 || goal_pt.y < 0 || goal_pt.x >= grid_w || goal_pt.y >= grid_h) {
            res.stop_code = "target_out_of_island_bounds";
            res.message = "蓝图指定坐标 world=(" + std::to_string(target_center.gx) + "," +
                          std::to_string(target_center.gz) + ") 超出当前岛屿缓存地图范围，已安全拦截";
            return false;
        }

        const auto walk_goal_opt = find_nearest_walkable_tile(nav.grid(), nav::TileCoord{goal_pt.x, goal_pt.y}, 6);
        if (!walk_goal_opt.has_value()) {
            res.stop_code = "target_not_walkable";
            res.message = "蓝图指定坐标 world=(" + std::to_string(target_center.gx) + "," +
                          std::to_string(target_center.gz) + ") 周边 6 格无可行走落脚点，已安全拦截";
            return false;
        }

        const nav::TileCoord walk_goal = *walk_goal_opt;
        ctx_.emit_log("【蓝图实机建设】已挂载岛屿地图，开始自动寻路前往指定建造点 world=(" +
                      std::to_string(target_center.gx) + "," + std::to_string(target_center.gz) +
                      ") / tile=(" + std::to_string(walk_goal.gx) + "," + std::to_string(walk_goal.gy) + ")…");

        VirtualJoystick joy(*ctx_.touch, *ctx_.mapper, *ctx_.clock);
        bool arrived = nav::navigate_session_to_tile(
            nav, ctx_, joy, walk_goal, cfg_.nav_timeout_s, /*arrival_radius_tiles=*/2.0);
        if (!arrived) {
            res.stop_code = "navigation_to_target_failed";
            res.message = "地图寻路未能在限时内抵达蓝图指定坐标 world=(" +
                          std::to_string(target_center.gx) + "," + std::to_string(target_center.gz) +
                          ")，已安全拦截，绝不在错误位置盲铺";
            return false;
        }

        // 到点后执行 1 次 M 图硬闭环确认真实站位；若存在明显位移漂移则自动补走 1 段并二次确认。
        if (!ctx_.should_stop()) {
            (void)nav.maybe_reprobe(ctx_, /*stalled=*/false, /*target_missing=*/false, /*force=*/true);
        }
        auto eval_arrival = [&]() {
            const nav::Pose2D p = nav.pose();
            const WorldCell wc = nav_grid_pos_to_world_cell(p.x, p.y, gx_min, gz_min, grid_h);
            const double err = std::hypot(static_cast<double>(wc.gx - target_center.gx),
                                          static_cast<double>(wc.gz - target_center.gz));
            return std::pair<WorldCell, double>{wc, err};
        };
        auto [arrived_wc, err] = eval_arrival();
        if (err > 6.0 && !ctx_.should_stop()) {
            ctx_.emit_log("【蓝图实机建设】首次闭环复核距目标仍偏 " +
                          std::to_string(static_cast<int>(std::lround(err))) + " 格，自动补走收口…");
            arrived = nav::navigate_session_to_tile(
                nav, ctx_, joy, walk_goal, std::min(45.0, cfg_.nav_timeout_s * 0.4), /*arrival_radius_tiles=*/1.8);
            if (!arrived) {
                res.stop_code = "navigation_to_target_failed";
                res.message = "补走收口未能抵达蓝图指定坐标，已安全拦截";
                return false;
            }
            if (!ctx_.should_stop()) {
                (void)nav.maybe_reprobe(ctx_, /*stalled=*/false, /*target_missing=*/false, /*force=*/true);
            }
            std::tie(arrived_wc, err) = eval_arrival();
        }
        if (err > 8.0) {
            res.stop_code = "navigation_to_target_failed";
            res.message = "到点闭环复核距指定目标偏差过大（" +
                          std::to_string(static_cast<int>(std::lround(err))) + " 格），已安全拦截";
            return false;
        }

        out_anchor_cell = arrived_wc;
        out_navigated = true;
        active_island_id_ = nav.island_id();
        if (nav.grid().has_elevation()) {
            const int elev_here = static_cast<int>(nav.grid().elevation_at(walk_goal.gx, walk_goal.gy));
            if (elev_here >= 1 && elev_here <= 4) {
                site_baseline_level_ = elev_here;
            }
        }
        res.navigated_to_target = true;
        res.arrived_world_cell = arrived_wc;
        res.arrival_error_tiles = err;
        ctx_.emit_log("【蓝图实机建设】已精准抵达指定建造区：实测站位 world=(" +
                      std::to_string(arrived_wc.gx) + "," + std::to_string(arrived_wc.gz) +
                      ")，目标中心=(" + std::to_string(target_center.gx) + "," +
                      std::to_string(target_center.gz) + ")，准备进入星球建设定点铺装！");
        sleep_s(0.40);
        return true;
    }

    void sleep_s(double sec) const {
        if (sec <= 0.0 || ctx_.should_stop()) return;
        if (ctx_.clock != nullptr) {
            ctx_.clock->sleep_s(sec);
        }
    }

    Point to_phys(Point ref_pt) const {
        if (ctx_.mapper != nullptr && ctx_.mapper->frame_width() > 0 && ctx_.mapper->frame_height() > 0) {
            const int w = ctx_.mapper->frame_width();
            const int h = ctx_.mapper->frame_height();
            return Point{
                std::clamp(static_cast<int>(std::lround(static_cast<double>(ref_pt.x) * w / 1280.0)), 0, w - 1),
                std::clamp(static_cast<int>(std::lround(static_cast<double>(ref_pt.y) * h / 720.0)), 0, h - 1),
            };
        }
        return Point{std::clamp(ref_pt.x, 0, 1279), std::clamp(ref_pt.y, 0, 719)};
    }

    std::optional<Image> capture_norm() {
        if (ctx_.should_stop() || ctx_.frames == nullptr) return std::nullopt;
        auto raw = ctx_.frames->capture();
        if (!raw.ok() || raw.value.empty()) return std::nullopt;
        Image bgr = (raw.value.channels() == 3) ? std::move(raw.value) : to_bgr24(raw.value.view());
        if (bgr.width() != 1280 || bgr.height() != 720) {
            return resize(bgr.view(), 1280, 720, InterpMode::Bilinear);
        }
        return bgr;
    }

    bool tap_ref(Point ref_pt, double post_delay_s = 0.25) {
        if (ctx_.should_stop() || ctx_.touch == nullptr) return false;
        const Point p = to_phys(ref_pt);
        if (!ctx_.touch->click(p.x, p.y)) {
            // 兼容 AndroidNativeControlUnitMgr 偶发瞬时 DispatchInputMessage ret=-1，退避 120ms 自动补点 1 次
            sleep_s(0.12);
            if (ctx_.should_stop() || !ctx_.touch->click(p.x, p.y)) return false;
        }
        sleep_s(post_delay_s);
        return true;
    }

    bool swipe_ref(Point from_ref, Point to_ref, int duration_ms, double post_delay_s = 0.30) {
        if (ctx_.should_stop() || ctx_.touch == nullptr) return false;
        const Point p1 = to_phys(from_ref);
        const Point p2 = to_phys(to_ref);
        for (int attempt = 0; attempt < 2; ++attempt) {
            if (ctx_.touch->swipe(p1.x, p1.y, p2.x, p2.y, duration_ms, 0)) {
                sleep_s(post_delay_s);
                return true;
            }
            sleep_s(0.14);
        }
        return false;
    }

    // 低频 4 步慢拖（down -> 4 次间隔 >=55ms move -> up）：避免 100Hz MaaControllerPostSwipeV2
    // 在 MuMu 虚拟屏触发 AndroidNativeControlUnitMgr DispatchInputMessage failed [ret=-1]！
    bool drag_ref_low_rate(Point from_ref, Point to_ref, int duration_ms, double post_delay_s = 0.45) {
        if (ctx_.should_stop() || ctx_.touch == nullptr) return false;
        const Point p1 = to_phys(from_ref);
        const Point p2 = to_phys(to_ref);
        constexpr int kSteps = 4;
        const double step_s = std::max(0.055, static_cast<double>(duration_ms) / 1000.0 / static_cast<double>(kSteps));
        for (int attempt = 0; attempt < 2; ++attempt) {
            bool ok = ctx_.touch->down(0, p1.x, p1.y, 1);
            if (ok) {
                sleep_s(0.055);
                for (int i = 1; i <= kSteps && ok && !ctx_.should_stop(); ++i) {
                    const int mx = p1.x + ((p2.x - p1.x) * i) / kSteps;
                    const int my = p1.y + ((p2.y - p1.y) * i) / kSteps;
                    ok = ctx_.touch->move(0, mx, my, 1);
                    if (ok) sleep_s(step_s);
                }
                const bool up_ok = ctx_.touch->up(0);
                ok = ok && up_ok;
            } else {
                (void)ctx_.touch->up(0);
            }
            if (ok) {
                sleep_s(post_delay_s);
                return true;
            }
            sleep_s(0.16);
        }
        return swipe_ref(from_ref, to_ref, duration_ms, post_delay_s);
    }

    std::string ocr_roi_concat(const ImageView& frame, const Rect& roi) const {
        if (ctx_.ocr == nullptr || frame.empty()) return {};
        const auto hits = ctx_.ocr->recognize(frame, roi.clamped(frame.width(), frame.height()));
        std::string merged;
        for (const auto& h : hits) {
            if (!h.text.empty()) {
                merged += h.text;
            }
        }
        return merged;
    }

    bool is_in_road_mode(const ImageView& frame) const {
        const std::string tool_text = ocr_roi_concat(frame, ui_.tool_label_roi);
        if (tool_text.find("铺设道路") != std::string::npos ||
            tool_text.find("清除道路") != std::string::npos ||
            tool_text.find("移动物品") != std::string::npos) {
            return true;
        }
        const std::string top_text = ocr_roi_concat(frame, ui_.top_road_label_roi);
        if (top_text.find("路面") != std::string::npos) {
            return true;
        }
        return false;
    }

    bool is_in_planet_build_hub(const ImageView& frame) const {
        if (is_in_road_mode(frame)) {
            return true;
        }
        const std::string items_text = ocr_roi_concat(frame, ui_.top_build_items_label_roi);
        if (items_text.find("物品") != std::string::npos) {
            return true;
        }
        const std::string subtab_text = ocr_roi_concat(frame, ui_.bottom_build_subtab_roi);
        if (subtab_text.find("全部") != std::string::npos ||
            subtab_text.find("基础家具") != std::string::npos ||
            subtab_text.find("路面") != std::string::npos ||
            subtab_text.find("印花") != std::string::npos) {
            return true;
        }
        return false;
    }

    bool ensure_road_mode_ready(BlueprintLiveRunResult& res) {
        auto frame = capture_norm();
        if (!frame) {
            res.stop_code = "capture_failed";
            res.message = "无法截取游戏画面，已零触控停止";
            return false;
        }
        if (is_in_road_mode(frame->view())) {
            return true;
        }

        // 若尚未进入星球建设主界面，尝试识别主世界顶栏「星球建设」入口（兼容不同账号顶栏图标数量）
        if (!is_in_planet_build_hub(frame->view())) {
            std::optional<Point> world_build_pt;
            if (ctx_.ocr != nullptr) {
                const std::string txt = ocr_roi_concat(frame->view(), Rect{1090, 62, 100, 32});
                if (txt.find("星球建设") != std::string::npos) {
                    world_build_pt = ui_.world_planet_build_btn;
                }
            }
            if (!world_build_pt.has_value()) {
                CoordMapper norm_mapper(1280, 720);
                world_build_pt = HudIconTinyClassifier::scan_top_bar_icon(
                    frame->view(), norm_mapper, HudIconClass::TopPlanetBuild, 0.72f);
            }

            if (world_build_pt.has_value()) {
                ctx_.emit_log("【蓝图实机建设】检测到主世界「星球建设」入口，自动进入建设模式并等待 3D 镜头拉远…");
                (void)tap_ref(*world_build_pt, 0.50);
                res.zero_touch_guaranteed = false;

                // 实测主世界切入星球建设存在约 2.2~3.5s 的 3D 镜头拉远动画，轮询最长 ~6.3s 等待界面稳定
                for (int poll = 0; poll < 14; ++poll) {
                    if (ctx_.should_stop()) {
                        res.stop_code = "cancelled";
                        res.message = "等待进入星球建设模式期间收到停止信号";
                        return false;
                    }
                    frame = capture_norm();
                    if (!frame) {
                        res.stop_code = "capture_failed";
                        res.message = "进入星球建设后截屏失败";
                        return false;
                    }
                    if (is_in_road_mode(frame->view())) {
                        return true;
                    }
                    if (is_in_planet_build_hub(frame->view())) {
                        sleep_s(0.25);
                        break;
                    }
                    sleep_s(0.45);
                }
            }
        }

        // 尝试点击星球建设顶栏第 2 项「路面」滚筒刷入口，并轮询确认切入（最多重试点击 1 次）
        if (!frame || !is_in_road_mode(frame->view())) {
            (void)tap_ref(ui_.top_road_tab_btn, 0.50);
            res.zero_touch_guaranteed = false;
            for (int poll = 0; poll < 6; ++poll) {
                if (ctx_.should_stop()) {
                    res.stop_code = "cancelled";
                    res.message = "等待切入路面子页期间收到停止信号";
                    return false;
                }
                frame = capture_norm();
                if (frame && is_in_road_mode(frame->view())) {
                    return true;
                }
                if (poll == 2) {
                    // 兜底补点一次，防止首次点击落在镜头收尾帧被吞
                    (void)tap_ref(ui_.top_road_tab_btn, 0.45);
                } else {
                    sleep_s(0.45);
                }
            }
        }
        if (!frame || !is_in_road_mode(frame->view())) {
            res.stop_code = "road_mode_not_ready";
            res.message = "未能确认进入「星球建设 -> 路面」界面，B1/B3 实机视觉门禁拦截，未执行任何铺路";
            return false;
        }
        return true;
    }

    bool ensure_pave_tool_ready(BlueprintLiveRunResult& res) {
        // 先确保底部子页签为「路面」（而非「印花」）
        (void)tap_ref(ui_.subtab_road_btn, 0.25);
        auto frame = capture_norm();
        if (!frame) return false;
        const std::string tool_text = ocr_roi_concat(frame->view(), ui_.tool_label_roi);
        if (tool_text.find("铺设道路") == std::string::npos) {
            (void)tap_ref(ui_.tool_pave_btn, 0.30);
            res.zero_touch_guaranteed = false;
            frame = capture_norm();
            if (!frame) return false;
            const std::string verify_text = ocr_roi_concat(frame->view(), ui_.tool_label_roi);
            if (!verify_text.empty() && verify_text.find("铺设道路") == std::string::npos) {
                res.stop_code = "pave_tool_unavailable";
                res.message = "未能切换到底部「铺设道路」工具，已停止";
                return false;
            }
        }
        return true;
    }

    std::optional<int> read_active_layer_capsule(const ImageView& frame) const {
        // MuMu 1280x720 实测：右侧层高白字「1层/2层/3层/4层」位于胶囊按钮 (1200..1245) 左侧的 x=[1141..1169], y=[143..158]！
        // 严禁把 ROI 放在 x>=1180（只会框到 ▲/▼ 图标而漏识数字）。
        auto parse_lv = [](const std::string& t) -> std::optional<int> {
            if (t.find('4') != std::string::npos) return 4;
            if (t.find('3') != std::string::npos) return 3;
            if (t.find('2') != std::string::npos) return 2;
            if (t.find('1') != std::string::npos) return 1;
            return std::nullopt;
        };
        if (const auto lv = parse_lv(ocr_roi_concat(frame, Rect{1125, 132, 62, 36})); lv.has_value()) {
            return lv;
        }
        return parse_lv(ocr_roi_concat(frame, Rect{1115, 124, 82, 52}));
    }

    bool switch_layer_capsule(int cur_level, int target_level) {
        if (cur_level == target_level) return true;
        int cur = cur_level;
        for (int step = 0; step < 6 && cur != target_level && !ctx_.should_stop(); ++step) {
            // MuMu 实测右侧层高胶囊 (1222, 150) 向下拖 +55px 升 1 层，向上拖 -55px 降 1 层；
            // 使用低频 4 步慢拖避免 100Hz swipe 触发虚拟屏 DispatchInputMessage ret=-1！
            const int dy = (target_level > cur) ? 55 : -55;
            if (!drag_ref_low_rate(Point{1222, 150}, Point{1222, 150 + dy}, 360, 0.55)) {
                sleep_s(0.20);
                continue;
            }
            if (auto f = capture_norm(); f.has_value()) {
                if (const auto obs = read_active_layer_capsule(f->view()); obs.has_value()) {
                    cur = *obs;
                    continue;
                }
            }
            cur += (target_level > cur) ? 1 : -1;
        }
        return cur == target_level;
    }

    std::optional<int> read_active_brush_size(const ImageView& frame) const {
        const std::string text = ocr_roi_concat(frame, ui_.brush_label_roi);
        if (text.find('3') != std::string::npos) return 3;
        if (text.find('2') != std::string::npos) return 2;
        if (text.find('1') != std::string::npos) return 1;
        return std::nullopt;
    }

    Point brush_anchor_for(int brush_size) const noexcept {
        if (brush_size >= 3) return ui_.brush_3_pt;
        if (brush_size == 2) return ui_.brush_2_pt;
        return ui_.brush_1_pt;
    }

    bool switch_brush_size(int target_brush, BlueprintLiveRunResult& res) {
        const int clamped = (target_brush >= 3) ? 3 : ((target_brush == 2) ? 2 : 1);
        auto frame = capture_norm();
        if (!frame) return false;
        const auto cur = read_active_brush_size(frame->view());
        if (cur.has_value() && *cur == clamped) {
            active_brush_size_ = clamped;
            return true;
        }
        const Point from_pt = brush_anchor_for(cur.value_or(active_brush_size_ > 0 ? active_brush_size_ : 1));
        const Point to_pt = brush_anchor_for(clamped);

        for (int attempt = 0; attempt < 2; ++attempt) {
            if (attempt == 0 && from_pt.x != to_pt.x) {
                (void)swipe_ref(from_pt, to_pt, 260, 0.25);
            } else {
                (void)tap_ref(to_pt, 0.25);
            }
            res.zero_touch_guaranteed = false;
            frame = capture_norm();
            if (!frame) return false;
            const auto after = read_active_brush_size(frame->view());
            if (after.has_value() && *after == clamped) {
                active_brush_size_ = clamped;
                ++res.brush_switches;
                return true;
            }
        }
        return false;
    }

    bool discover_required_materials(const std::set<std::string>& needed_materials,
                                     BlueprintLiveRunResult& res) {
        slot_cache_.clear();
        current_material_page_ = 0;

        auto all_found = [&]() {
            for (const auto& id : needed_materials) {
                if (slot_cache_.find(id) == slot_cache_.end()) return false;
            }
            return true;
        };

        for (int page = 0; page < ui_.max_material_pages; ++page) {
            if (ctx_.should_stop()) break;
            if (page > 0) {
                (void)swipe_ref(ui_.slot_swipe_right, ui_.slot_swipe_left, 360, 0.35);
                current_material_page_ = page;
            }

            std::size_t new_on_page = 0u;
            std::string prev_name;
            int duplicate_tail = 0;

            for (int slot = 0; slot < ui_.slots_per_page; ++slot) {
                if (ctx_.should_stop()) break;
                const int cx = static_cast<int>(std::lround(ui_.slot_first_x + slot * ui_.slot_step_x));
                if (cx + ui_.slot_box_w / 2 > 1270) break;
                const Point tap_pt{cx, ui_.slot_center_y};

                (void)tap_ref(tap_pt, 0.22);
                res.zero_touch_guaranteed = false;
                auto frame = capture_norm();
                if (!frame) return false;

                const bool gold = has_gold_selection_frame(frame->view(), tap_pt, ui_.slot_box_w, ui_.slot_box_h);
                const std::string raw_name = ocr_roi_concat(frame->view(), ui_.selected_material_name_roi);
                if (!gold && raw_name.empty()) {
                    // 到达已解锁材质列表末尾（空槽位无金框且无名称变化）
                    break;
                }
                if (!raw_name.empty() && raw_name == prev_name && !gold) {
                    ++duplicate_tail;
                    if (duplicate_tail >= 2) break;
                    continue;
                }
                duplicate_tail = 0;
                prev_name = raw_name;

                if (const auto mat = resolve_road_material_text(raw_name, catalog_); mat.has_value()) {
                    active_material_id_ = mat->id;
                    if (slot_cache_.find(mat->id) == slot_cache_.end()) {
                        slot_cache_[mat->id] = DiscoveredMaterialSlot{
                            mat->id, raw_name, page, slot, tap_pt, gold,
                        };
                        ++new_on_page;
                    }
                    if (all_found()) {
                        return true;
                    }
                }
            }
            if (new_on_page == 0u && page > 0) {
                break;
            }
        }
        return !slot_cache_.empty();
    }

    bool navigate_material_page(int target_page) {
        while (current_material_page_ < target_page && !ctx_.should_stop()) {
            if (!swipe_ref(ui_.slot_swipe_right, ui_.slot_swipe_left, 360, 0.35)) return false;
            ++current_material_page_;
        }
        while (current_material_page_ > target_page && !ctx_.should_stop()) {
            if (!swipe_ref(ui_.slot_swipe_left, ui_.slot_swipe_right, 360, 0.35)) return false;
            --current_material_page_;
        }
        return current_material_page_ == target_page;
    }

    bool select_material(const DiscoveredMaterialSlot& slot, BlueprintLiveRunResult& res) {
        if (active_material_id_ == slot.material_id) return true;
        if (!navigate_material_page(slot.page_index)) return false;
        if (!tap_ref(slot.tap_point, 0.25)) return false;
        res.zero_touch_guaranteed = false;
        auto frame = capture_norm();
        if (!frame) return false;
        const std::string raw_name = ocr_roi_concat(frame->view(), ui_.selected_material_name_roi);
        const auto resolved = resolve_road_material_text(raw_name, catalog_);
        if (resolved.has_value() && resolved->id == slot.material_id) {
            active_material_id_ = slot.material_id;
            ++res.material_switches;
            return true;
        }
        // 若金框命中且无 OCR 冲突，亦认可槽位切换成功
        if (raw_name.empty() &&
            has_gold_selection_frame(frame->view(), slot.tap_point, ui_.slot_box_w, ui_.slot_box_h)) {
            active_material_id_ = slot.material_id;
            ++res.material_switches;
            return true;
        }
        return false;
    }

    bool calibrate_viewport(WorldCell anchor_cell, bool center_camera_probe, BlueprintLiveRunResult& res) {
        bool had_unsaved_before = false;
        if (auto init_f = capture_norm(); init_f.has_value()) {
            had_unsaved_before = is_right_action_button_lit(init_f->view(), ui_.undo_btn, ui_.right_btn_radius);
        }
        int probe_ground_taps = 0;

        const int mid_y = 270;
        const std::vector<Point> probe_candidates = center_camera_probe
            ? std::vector<Point>{
                  Point{640, mid_y},
                  Point{560, mid_y},
                  Point{720, mid_y},
                  Point{640, mid_y - 45},
              }
            : std::vector<Point>{
                  Point{590, mid_y},
                  Point{510, mid_y - 10},
                  Point{710, mid_y + 10},
                  Point{610, mid_y + 55},
              };

        Point center0{};
        double cw0 = 0.0;
        double ch0 = 0.0;
        bool center_ok = false;

        for (const Point& probe_pt : probe_candidates) {
            if (!rect_contains(ui_.safe_viewport, probe_pt)) continue;

            // 防误落砖守卫：若该探针点上已存在绿框，直接零触控读取包围盒，绝不二次点击落砖！
            auto frame = capture_norm();
            if (!frame) return false;
            PreviewProbeResult box = probe_road_preview_box(frame->view(), probe_pt, 55, 45);
            const bool valid_existing_box =
                box.found && !box.blocked &&
                box.bbox.w >= 40 && box.bbox.w <= 125 &&
                box.bbox.h >= 32 && box.bbox.h <= 105;
            if (!valid_existing_box && !box.blocked) {
                if (!tap_ref(probe_pt, 0.30)) return false;
                ++probe_ground_taps;
                res.zero_touch_guaranteed = false;
                frame = capture_norm();
                if (!frame) return false;
                box = probe_road_preview_box(frame->view(), probe_pt);
            }
            const auto fg = flower_grid_near(frame->view(), probe_pt);

            if (box.blocked && !box.found) {
                continue;
            }

            double cw = 0.0;
            double ch = 0.0;
            Point center = probe_pt;

            if (box.found && box.bbox.w >= 32 && box.bbox.w <= 150 && box.bbox.h >= 24 && box.bbox.h <= 125) {
                cw = static_cast<double>(box.bbox.w);
                ch = static_cast<double>(box.bbox.h);
                center = box.center;
            }
            if (fg.has_value()) {
                const double gw = std::abs(fg->right.first);
                const double gh = std::abs(fg->down.second);
                if (gw >= 32.0 && gw <= 150.0 && gh >= 24.0 && gh <= 125.0) {
                    if (cw <= 0.0) {
                        cw = gw;
                        ch = gh;
                        center = fg->center;
                    } else {
                        cw = 0.65 * cw + 0.35 * gw;
                        ch = 0.65 * ch + 0.35 * gh;
                    }
                }
            }
            if (cw >= 48.0 && ch >= 38.0) {
                center0 = center;
                cw0 = cw;
                ch0 = ch;
                center_ok = true;
                break;
            }
        }
        if (!center_ok) return false;

        calib_.calibrated = true;
        calib_.anchor_cell = anchor_cell;
        calib_.anchor_px_x = static_cast<double>(center0.x);
        calib_.anchor_px_y = static_cast<double>(center0.y);
        calib_.cam_anchor_gx = static_cast<double>(anchor_cell.gx);
        calib_.cam_anchor_gz = static_cast<double>(anchor_cell.gz);
        calib_.cell_w_px = cw0;
        calib_.cell_h_px = ch0;
        calib_.has_homography = false;
        calib_.homography_rms_px = 0.0;

        // 第 2 步：零落砖多点单推拟合 3x3 透视单应性 H（先测紧邻 +1E/+1N/-1N 精确局域基与偏航角，再测视口四角捕捉 3D 透视梯形）。
        // 每个探针点均为不同世界格且先检查距已探格 >= 36px，严禁对任何格双击（保证零杂砖）。
        std::vector<std::pair<std::pair<double, double>, std::pair<double, double>>> corr;
        std::vector<Point> visited_centers;
        corr.push_back({{0.0, 0.0}, {static_cast<double>(center0.x), static_cast<double>(center0.y)}});
        visited_centers.push_back(center0);

        const Rect inner_probe_bounds{
            ui_.safe_viewport.x + 38,
            ui_.safe_viewport.y + 24,
            std::max(1, ui_.safe_viewport.w - 76),
            std::max(1, ui_.safe_viewport.h - 48),
        };
        auto probe_distinct_cell = [&](int dgx, int dgz, Point pred) -> std::optional<Point> {
            if (ctx_.should_stop() || !rect_contains(inner_probe_bounds, pred)) return std::nullopt;
            for (const Point& vc : visited_centers) {
                if (std::hypot(static_cast<double>(pred.x - vc.x), static_cast<double>(pred.y - vc.y)) < 36.0) {
                    return std::nullopt;
                }
            }
            if (!tap_ref(pred, 0.24)) return std::nullopt;
            ++probe_ground_taps;
            res.zero_touch_guaranteed = false;
            auto f = capture_norm();
            if (!f) return std::nullopt;
            const PreviewProbeResult b = probe_road_preview_box(
                f->view(), pred,
                static_cast<int>(std::lround(cw0 * 0.72)),
                static_cast<int>(std::lround(ch0 * 0.72)));
            if (!b.found || b.blocked) return std::nullopt;
            for (const Point& vc : visited_centers) {
                if (std::hypot(static_cast<double>(b.center.x - vc.x), static_cast<double>(b.center.y - vc.y)) < 32.0) {
                    return std::nullopt;
                }
            }
            if (std::abs(b.center.x - pred.x) > static_cast<int>(std::lround(cw0 * 0.48)) ||
                std::abs(b.center.y - pred.y) > static_cast<int>(std::lround(ch0 * 0.48))) {
                return std::nullopt;
            }
            visited_centers.push_back(b.center);
            corr.push_back({{static_cast<double>(dgx), static_cast<double>(dgz)},
                            {static_cast<double>(b.center.x), static_cast<double>(b.center.y)}});
            return b.center;
        };

        // 先探紧邻基向量：+1 东, +1 北, -1 南
        double ex_x = cw0, ex_y = 0.0;
        double en_x = 0.0, en_y = -ch0;
        if (const auto pe = probe_distinct_cell(1, 0, Point{center0.x + static_cast<int>(std::lround(cw0)), center0.y});
            pe.has_value()) {
            ex_x = static_cast<double>(pe->x - center0.x);
            ex_y = static_cast<double>(pe->y - center0.y);
            calib_.cell_w_px = std::clamp(std::hypot(ex_x, ex_y), 36.0, 145.0);
        }
        std::optional<Point> pn = probe_distinct_cell(
            0, 1, Point{center0.x, center0.y - static_cast<int>(std::lround(ch0))});
        std::optional<Point> ps = probe_distinct_cell(
            0, -1, Point{center0.x, center0.y + static_cast<int>(std::lround(ch0))});
        if (pn.has_value() && ps.has_value()) {
            en_x = 0.5 * static_cast<double>(pn->x - ps->x);
            en_y = 0.5 * static_cast<double>(pn->y - ps->y);
            calib_.cell_h_px = std::clamp(std::hypot(en_x, en_y), 28.0, 125.0);
        } else if (pn.has_value()) {
            en_x = static_cast<double>(pn->x - center0.x);
            en_y = static_cast<double>(pn->y - center0.y);
            calib_.cell_h_px = std::clamp(std::hypot(en_x, en_y), 28.0, 125.0);
        } else if (ps.has_value()) {
            en_x = static_cast<double>(center0.x - ps->x);
            en_y = static_cast<double>(center0.y - ps->y);
            calib_.cell_h_px = std::clamp(std::hypot(en_x, en_y), 28.0, 125.0);
        }

        // 再利用实测局域基向量探测 4 个视口远角 (±3E, ±2N 或 ±2E, ±2N)，精准捕捉 3D 透视梯形
        const std::array<std::pair<int, int>, 4> corners = {{{-3, 2}, {3, 2}, {-3, -2}, {3, -2}}};
        for (const auto& [dgx, dgz] : corners) {
            Point pred{
                static_cast<int>(std::lround(static_cast<double>(center0.x) + dgx * ex_x + dgz * en_x)),
                static_cast<int>(std::lround(static_cast<double>(center0.y) + dgx * ex_y + dgz * en_y)),
            };
            if (!rect_contains(inner_probe_bounds, pred)) {
                const int dgx2 = (dgx > 0) ? 2 : -2;
                const int dgz2 = (dgz > 0) ? 1 : -1;
                pred = Point{
                    static_cast<int>(std::lround(static_cast<double>(center0.x) + dgx2 * ex_x + dgz2 * en_x)),
                    static_cast<int>(std::lround(static_cast<double>(center0.y) + dgx2 * ex_y + dgz2 * en_y)),
                };
                (void)probe_distinct_cell(dgx2, dgz2, pred);
            } else {
                (void)probe_distinct_cell(dgx, dgz, pred);
            }
        }

        if (corr.size() >= 5u) {
            std::array<double, 9> h_mat{};
            std::array<double, 9> inv_h{};
            double rms = 0.0;
            if (fit_road_viewport_homography(corr, h_mat, inv_h, rms) && rms <= 8.5) {
                calib_.homography = h_mat;
                calib_.inv_homography = inv_h;
                calib_.homography_rms_px = rms;
                calib_.has_homography = true;
            }
        }
        // 实机「路面 -> 铺设道路」在选中材质时单击即落砖：标定完毕后立刻点右侧撤销清空全部探针试铺砖，
        // 再通过「移动物品 -> 铺设道路」零地面触控清除绿框，保证标定阶段 0 杂砖残留！
        undo_calibration_probes(probe_ground_taps, had_unsaved_before);
        clear_road_preview_cursor();
        if (!calib_.has_homography && (calib_.cell_w_px < 54.0 || calib_.cell_h_px < 42.0)) {
            calib_.calibrated = false;
            return false;
        }
        return true;
    }

    // 真恒速左摇杆持杆移镜（touch_down 圆心 -> 35ms 推满至 r=54 -> 恒速持杆 hold_ms -> touch_up）；
    // 无多指原始触控（如无障碍模式）时安全退回 swipe_ref，确保全后端兼容。
    bool hold_pan_joystick(double ux, double uy, int hold_ms) {
        if (ctx_.touch == nullptr || ctx_.should_stop()) return false;
        const Point start_ref = ui_.pan_joystick_center;
        const Point end_ref{
            ui_.pan_joystick_center.x + static_cast<int>(std::lround(ux * ui_.pan_joystick_radius)),
            ui_.pan_joystick_center.y + static_cast<int>(std::lround(uy * ui_.pan_joystick_radius)),
        };
        const Point p0 = to_phys(start_ref);
        const Point p1 = to_phys(end_ref);
        const int clamped_ms = std::clamp(hold_ms, 80, 1200);
        if (ctx_.touch->capability().high_freq_touch) {
            for (int attempt = 0; attempt < 3 && !ctx_.should_stop(); ++attempt) {
                if (!ctx_.touch->down(0, p0.x, p0.y, 1)) {
                    (void)ctx_.touch->up(0);
                    sleep_s(0.14);
                    continue;
                }
                sleep_s(0.055);
                if (!ctx_.touch->move(0, p1.x, p1.y, 1)) {
                    (void)ctx_.touch->up(0);
                    sleep_s(0.14);
                    continue;
                }
                sleep_s(static_cast<double>(clamped_ms) / 1000.0);
                (void)ctx_.touch->up(0);
                sleep_s(0.28);
                return true;
            }
            return false;
        }
        return swipe_ref(start_ref, end_ref, clamped_ms, 0.28);
    }

    fs::path pan_calib_path() const {
        const fs::path ov = resolve_overrides();
        return ov.empty() ? fs::path{} : (ov / "blueprints" / "pan_joystick_calib.json");
    }

    void load_pan_joystick_calib_if_present() {
        const fs::path p = pan_calib_path();
        if (p.empty()) return;
        std::error_code ec;
        if (!fs::is_regular_file(p, ec) || ec) return;
        std::ifstream ifs(p, std::ios::binary);
        if (!ifs.is_open()) return;
        std::string raw((std::istreambuf_iterator<char>(ifs)), std::istreambuf_iterator<char>());
        const auto parsed = parse_json(raw);
        if (!parsed.ok() || !parsed.value.is_object()) return;
        const auto& obj = parsed.value;
        // 仅加载 schemaVersion >= 2 的双时长线性标定文件，自动作废旧版单时长死区估算文件。
        if (const auto* sv = obj.find("schemaVersion"); !sv || !sv->is_number() || sv->as_int() < 2) {
            return;
        }
        if (const auto* vx = obj.find("panPxPerSecX"); vx && vx->is_number() && vx->as_double() >= 60.0) {
            calib_.pan_px_per_sec_x = std::clamp(vx->as_double(), 60.0, 700.0);
        } else {
            return;
        }
        if (const auto* vy = obj.find("panPxPerSecY"); vy && vy->is_number() && vy->as_double() >= 55.0) {
            calib_.pan_px_per_sec_y = std::clamp(vy->as_double(), 55.0, 700.0);
        } else {
            return;
        }
        if (const auto* bx = obj.find("panBiasPxX"); bx && bx->is_number()) {
            calib_.pan_bias_px_x = std::clamp(bx->as_double(), -60.0, 90.0);
        }
        if (const auto* by = obj.find("panBiasPxY"); by && by->is_number()) {
            calib_.pan_bias_px_y = std::clamp(by->as_double(), -60.0, 90.0);
        }
        calib_.pan_joystick_calibrated = true;
    }

    void save_pan_joystick_calib() const {
        const fs::path p = pan_calib_path();
        if (p.empty()) return;
        std::error_code ec;
        fs::create_directories(p.parent_path(), ec);
        if (ec) return;
        JsonValue obj = JsonValue::object();
        obj.set("schemaVersion", 2);
        obj.set("panPxPerSecX", calib_.pan_px_per_sec_x);
        obj.set("panPxPerSecY", calib_.pan_px_per_sec_y);
        obj.set("panBiasPxX", calib_.pan_bias_px_x);
        obj.set("panBiasPxY", calib_.pan_bias_px_y);
        obj.set("panCellsPerSecX", calib_.pan_cells_per_sec_x());
        obj.set("panCellsPerSecY", calib_.pan_cells_per_sec_y());
        obj.set("cellWPx", calib_.cell_w_px);
        obj.set("cellHPx", calib_.cell_h_px);
        obj.set("updatedAtMs", now_epoch_ms());
        const fs::path tmp = p.string() + ".tmp";
        {
            std::ofstream ofs(tmp, std::ios::binary | std::ios::trunc);
            if (!ofs.is_open()) return;
            const std::string dump = obj.dump() + "\n";
            ofs.write(dump.data(), static_cast<std::streamsize>(dump.size()));
            if (!ofs.good()) return;
        }
        fs::rename(tmp, p, ec);
        if (ec) {
            fs::remove(p, ec);
            ec.clear();
            fs::rename(tmp, p, ec);
        }
    }

    void apply_world_camera_delta(double d_cam_gx, double d_cam_gz) noexcept {
        calib_.cam_anchor_gx += d_cam_gx;
        calib_.cam_anchor_gz += d_cam_gz;
        if (calib_.has_homography) {
            const Point a_pt = calib_.world_to_screen(calib_.anchor_cell);
            calib_.anchor_px_x = static_cast<double>(a_pt.x);
            calib_.anchor_px_y = static_cast<double>(a_pt.y);
        } else {
            calib_.anchor_px_x -= d_cam_gx * calib_.cell_w_px;
            calib_.anchor_px_y += d_cam_gz * calib_.cell_h_px;
        }
    }

    void apply_measured_pan_shift(double dx_px, double dy_px) noexcept {
        if (calib_.has_homography) {
            const double cx = static_cast<double>(ui_.safe_viewport.x) + ui_.safe_viewport.w * 0.5;
            const double cy = static_cast<double>(ui_.safe_viewport.y) + ui_.safe_viewport.h * 0.5;
            const auto r0 = calib_.screen_to_world_rel(cx, cy);
            const auto r1 = calib_.screen_to_world_rel(cx + dx_px, cy + dy_px);
            if (r0.has_value() && r1.has_value()) {
                // 画面景物向右移 (+dx_px) <=> 镜头世界坐标向左移 (r0 - r1)
                apply_world_camera_delta(r0->first - r1->first, r0->second - r1->second);
                return;
            }
        }
        calib_.cam_anchor_gx -= dx_px / std::max(10.0, calib_.cell_w_px);
        calib_.cam_anchor_gz += dy_px / std::max(10.0, calib_.cell_h_px);
        calib_.anchor_px_x += dx_px;
        calib_.anchor_px_y += dy_px;
    }

    static bool ortho_peak_distinct(double r1, double r2, double min_r1, double min_margin) noexcept {
        if (r1 < min_r1) return false;
        const double margin = r1 - r2;
        if (margin >= min_margin) return true;
        // 高相关区（r1 >= 0.90）残差 (1 - r1) 极小，采用相对残差比 (1 - r2) / (1 - r1) 避免误杀 r1=0.98 级超高置信峰值
        if (r1 >= 0.90) {
            const double err1 = std::max(1e-4, 1.0 - r1);
            const double err2 = std::max(1e-4, 1.0 - r2);
            return (err2 / err1) >= 1.35 && margin >= 0.012;
        }
        return false;
    }

    // 尝试用当前帧在全局正射世界拼接图中执行闭环重定位：
    // - 始终保留完整 ±2.2x±1.8 格搜索域以确保 >=0.9 格竞争旁瓣 r2 评估完整且永不裁切真峰；
    // - 小残差（<=0.55 格）支持高相关区精细拉回；大跨度跳变（>0.55 格）严禁走低 margin 旁路，
    //   强制通过 is_valid_mosaic_slam_match 的绝对峰值间隔门限，避免空雪地/周期纹理误跳。
    bool try_mosaic_loop_closure(const OrthoPatch& after_ortho,
                                 BlueprintLiveRunResult& res,
                                 bool tight_window = false) {
        // 一旦场景发生 3D 高程形变（1 层深坑 / 3 层崖壁），2D 平地单应性 H 不再对全局成立；
        // 禁用 2D 全局拼接 SLAM 强行纠偏，杜绝立体悬崖视差制造 0.3~0.5 格虚假回锚拉偏（由高精度短步相邻帧 BP_PAN 接管）。
        if (!mosaic_.ready() || terrain_3d_modified_) return false;
        const OrthoShiftResult snap = mosaic_.relocalize(
            after_ortho, calib_.cam_anchor_gx, calib_.cam_anchor_gz, 22, 18);
        const double jump = std::hypot(snap.d_cam_gx, snap.d_cam_gz);
        const bool conf_ok = is_valid_mosaic_slam_match(jump, snap.r1, snap.r2, tight_window);
        const bool ok = snap.valid && snap.overlap_px >= 900 && conf_ok &&
                        std::abs(snap.d_cam_gx) <= 2.2 && std::abs(snap.d_cam_gz) <= 1.8;
        ctx_.emit_level_log(common::LogLevel::Debug,
                            "[BP_SLAM] ok=" + std::to_string(ok ? 1 : 0) +
                            " tight=" + std::to_string(tight_window ? 1 : 0) +
                            " d=(" + std::to_string(snap.d_cam_gx).substr(0, 5) + "," +
                            std::to_string(snap.d_cam_gz).substr(0, 5) + ") r1=" +
                            std::to_string(snap.r1).substr(0, 5) + " r2=" +
                            std::to_string(snap.r2).substr(0, 5) + " ov=" + std::to_string(snap.overlap_px));
        if (ok) {
            apply_world_camera_delta(snap.d_cam_gx, snap.d_cam_gz);
            mosaic_.stamp(after_ortho, calib_.cam_anchor_gx, calib_.cam_anchor_gz);
            ++res.mosaic_loop_closures;
            return true;
        }
        return false;
    }

    // 首次真正移镜前（画面中心已有已铺高对比度地标砖时），用双时长 (130ms & 310ms) 双向往返 + 单应正射配准标定
    // 左摇杆两参数线性运动学模型 shift_px = v * hold_s + bias_px，彻底规避透视缩放失真与 145px 截断。
    void calibrate_pan_joystick(BlueprintLiveRunResult& res, bool in_road_mode = true) {
        if (ctx_.should_stop()) return;
        if (in_road_mode) {
            clear_road_preview_cursor();
        }
        constexpr int kShortMs = 130;
        constexpr int kLongMs = 310;

        auto measure_axis_at_ms = [&](double ux, double uy, int hold_ms) -> std::optional<double> {
            std::array<std::optional<std::pair<double, double>>, 2> leg_world_deltas{};
            std::array<bool, 2> leg_zero_motion{false, false};
            const std::array<double, 2> signs = {1.0, -1.0};
            const double scale_px = (std::abs(ux) >= std::abs(uy)) ? calib_.cell_w_px : calib_.cell_h_px;
            for (std::size_t k = 0; k < 2u; ++k) {
                const double sgn = signs[k];
                auto f0 = capture_norm();
                if (!f0) return std::nullopt;
                if (!hold_pan_joystick(ux * sgn, uy * sgn, hold_ms)) return std::nullopt;
                ++res.camera_pans;
                res.zero_touch_guaranteed = false;
                auto f1 = capture_norm();
                if (!f1) return std::nullopt;

                common::MotionObservabilityConfig bp_cal_cfg{};
                bp_cal_cfg.preset = common::MotionMaskPreset::BlueprintBuild;
                bp_cal_cfg.enable_far_band = true;
                const common::MotionEvidence cal_me =
                    common::evaluate_motion_evidence(f0->view(), f1->view(), {}, bp_cal_cfg);
                if (cal_me.verdict == common::MotionVerdict::CaptureStale ||
                    cal_me.verdict == common::MotionVerdict::ConfirmedStationary) {
                    leg_zero_motion[k] = true;
                    continue;
                }
                const OrthoPatch o0 = warp_frame_to_ortho(f0->view(), calib_);
                const OrthoPatch o1 = warp_frame_to_ortho(f1->view(), calib_);
                const double ortho_zmad = compute_ortho_zero_mad(o0, o1);
                const OrthoShiftResult om = correlate_ortho_patches(o0, o1, 32, 24);
                if (cal_me.verdict == common::MotionVerdict::Unobservable && !cal_me.periodic_ambiguous &&
                    ortho_zmad < 6.8 && om.valid &&
                    is_ortho_zero_motion_dominant(om.d_cam_gx, om.d_cam_gz, om.r1, om.r2)) {
                    leg_zero_motion[k] = true;
                    continue;
                }
                if (cal_me.verdict == common::MotionVerdict::Unobservable && cal_me.periodic_ambiguous) {
                    // 纯周期地砖无远景参照时不可标定，跳过该程避免把周期混叠记入零位移或伪造步长。
                    continue;
                }
                if (om.valid && om.r1 >= 0.58 && (om.r1 - om.r2 >= 0.08 || om.r1 >= 0.80)) {
                    // 摇杆推向 (ux*sgn, uy*sgn)：+ux => +gx，-uy(向上推北) => +gz
                    const double proj_cells = om.d_cam_gx * (ux * sgn) - om.d_cam_gz * (uy * sgn);
                    const double proj_px = proj_cells * scale_px;
                    if (proj_px >= 8.0 && proj_px <= 260.0) {
                        leg_world_deltas[k] = std::make_pair(om.d_cam_gx, om.d_cam_gz);
                        continue;
                    }
                }
                if (const auto m = measure_camera_shift_px(f0->view(), f1->view()); m.has_value()) {
                    const double proj_px = -(m->first * ux * sgn + m->second * uy * sgn);
                    if (proj_px >= 8.0 && proj_px <= 260.0) {
                        leg_world_deltas[k] = std::make_pair(
                            -m->first / std::max(10.0, calib_.cell_w_px),
                            +m->second / std::max(10.0, calib_.cell_h_px));
                    }
                }
            }
            // 对称与丢触控双守卫：双程均有测值累加净残差；若单程确认为零位移（摇杆漏触），则如实累加另一程位移绝不留下整格偏移！
            if (leg_world_deltas[0].has_value() && leg_world_deltas[1].has_value()) {
                apply_world_camera_delta(leg_world_deltas[0]->first + leg_world_deltas[1]->first,
                                         leg_world_deltas[0]->second + leg_world_deltas[1]->second);
                const double p0 = (leg_world_deltas[0]->first * ux - leg_world_deltas[0]->second * uy) * scale_px;
                const double p1 = -(leg_world_deltas[1]->first * ux - leg_world_deltas[1]->second * uy) * scale_px;
                return 0.5 * (p0 + p1);
            }
            if (leg_world_deltas[0].has_value()) {
                if (leg_zero_motion[1]) {
                    apply_world_camera_delta(leg_world_deltas[0]->first, leg_world_deltas[0]->second);
                }
                return (leg_world_deltas[0]->first * ux - leg_world_deltas[0]->second * uy) * scale_px;
            }
            if (leg_world_deltas[1].has_value()) {
                if (leg_zero_motion[0]) {
                    apply_world_camera_delta(leg_world_deltas[1]->first, leg_world_deltas[1]->second);
                }
                return -(leg_world_deltas[1]->first * ux - leg_world_deltas[1]->second * uy) * scale_px;
            }
            return std::nullopt;
        };

        auto fit_axis = [&](double ux, double uy, double& out_v, double& out_b) -> bool {
            const auto d1 = measure_axis_at_ms(ux, uy, kShortMs);
            const auto d2 = measure_axis_at_ms(ux, uy, kLongMs);
            const double t1 = static_cast<double>(kShortMs) / 1000.0;
            const double t2 = static_cast<double>(kLongMs) / 1000.0;
            if (d1.has_value() && d2.has_value() && (*d2 - *d1) >= 8.0) {
                const double slope = (*d2 - *d1) / (t2 - t1);
                const double bias = *d1 - slope * t1;
                out_v = std::clamp(slope, 60.0, 680.0);
                out_b = std::clamp(bias, -55.0, 95.0);
                return true;
            }
            if (d2.has_value()) {
                out_v = std::clamp(*d2 / std::max(0.10, t2 - 0.04), 60.0, 680.0);
                out_b = -out_v * 0.04;
                return true;
            }
            if (d1.has_value()) {
                out_v = std::clamp(*d1 / std::max(0.06, t1 - 0.04), 60.0, 680.0);
                out_b = -out_v * 0.04;
                return true;
            }
            return false;
        };

        double vx = calib_.pan_px_per_sec_x, bx = calib_.pan_bias_px_x;
        double vy = calib_.pan_px_per_sec_y, by = calib_.pan_bias_px_y;
        const bool ok_x = fit_axis(1.0, 0.0, vx, bx);
        const bool ok_y = fit_axis(0.0, 1.0, vy, by);
        if (ok_x) {
            calib_.pan_px_per_sec_x = vx;
            calib_.pan_bias_px_x = bx;
        }
        if (ok_y) {
            calib_.pan_px_per_sec_y = vy;
            calib_.pan_bias_px_y = by;
        }
        if (ok_x || ok_y) {
            calib_.pan_joystick_calibrated = true;
            save_pan_joystick_calib();
            ctx_.emit_log("【蓝图实机建设】左摇杆双时长标定完成：X=" +
                          std::to_string(static_cast<int>(std::lround(calib_.pan_px_per_sec_x))) + "px/s (" +
                          std::to_string(calib_.pan_cells_per_sec_x()).substr(0, 4) + "格/s, bias=" +
                          std::to_string(static_cast<int>(std::lround(calib_.pan_bias_px_x))) + "px) | Y=" +
                          std::to_string(static_cast<int>(std::lround(calib_.pan_px_per_sec_y))) + "px/s (" +
                          std::to_string(calib_.pan_cells_per_sec_y()).substr(0, 4) + "格/s, bias=" +
                          std::to_string(static_cast<int>(std::lround(calib_.pan_bias_px_y))) + "px)");
            if (auto f_post = capture_norm(); f_post.has_value()) {
                (void)try_mosaic_loop_closure(warp_frame_to_ortho(f_post->view(), calib_), res);
            }
        }
    }

    // 标定后撤回全部试铺探针砖：实机单击即落砖，按实际地面探针次数点击右侧撤销圆钮直至恢复标定前状态。
    void undo_calibration_probes(int probe_taps, bool had_unsaved_before) {
        if (probe_taps <= 0 || ctx_.should_stop()) return;
        const int max_undos = had_unsaved_before ? probe_taps : (probe_taps + 2);
        for (int i = 0; i < max_undos && !ctx_.should_stop(); ++i) {
            auto f = capture_norm();
            if (!f) break;
            if (!is_right_action_button_lit(f->view(), ui_.undo_btn, ui_.right_btn_radius)) {
                break;
            }
            if (!tap_ref(ui_.undo_btn, 0.24)) break;
        }
    }

    bool is_in_terrain_mode(const ImageView& frame) const {
        const std::string top_text = ocr_roi_concat(frame, ui_.top_terrain_label_roi);
        return top_text.find("山体") != std::string::npos;
    }

    bool is_in_water_mode(const ImageView& frame) const {
        const std::string top_text = ocr_roi_concat(frame, ui_.top_water_label_roi);
        return top_text.find("河流") != std::string::npos;
    }

    enum class PlanetTopTab : std::uint8_t {
        Road = 0,
        Terrain = 1,
        Water = 2,
    };

    bool switch_planet_top_tab(PlanetTopTab target, BlueprintLiveRunResult& res) {
        if (active_top_tab_ == target) return true;
        Point tab_pt = ui_.top_road_tab_btn;
        if (target == PlanetTopTab::Terrain) tab_pt = ui_.top_terrain_tab_btn;
        else if (target == PlanetTopTab::Water) tab_pt = ui_.top_water_tab_btn;

        for (int attempt = 0; attempt < 2 && !ctx_.should_stop(); ++attempt) {
            if (!tap_ref(tab_pt, 0.55)) return false;
            res.zero_touch_guaranteed = false;
            auto frame = capture_norm();
            if (!frame) return false;
            bool ok = false;
            if (target == PlanetTopTab::Road) {
                ok = is_in_road_mode(frame->view());
            } else if (target == PlanetTopTab::Terrain) {
                const std::string t = ocr_roi_concat(frame->view(), ui_.tool_label_roi);
                ok = is_in_terrain_mode(frame->view()) ||
                     t.find("改造地形") != std::string::npos || t.find("清除地形") != std::string::npos;
            } else {
                const std::string t = ocr_roi_concat(frame->view(), ui_.tool_label_roi);
                ok = is_in_water_mode(frame->view()) ||
                     t.find("改造地形") != std::string::npos || t.find("清除地形") != std::string::npos;
            }
            if (ok) {
                active_top_tab_ = target;
                active_brush_size_ = 0; // 切页签后重读笔刷滑块状态
                if (target != PlanetTopTab::Road) {
                    active_material_id_.clear();
                    current_material_page_ = 0;
                } else {
                    (void)ensure_pave_tool_ready(res);
                }
                return true;
            }
        }
        return false;
    }

    std::optional<Image> capture_without_active_cursor(Point restore_tool_btn) {
        if (ctx_.should_stop()) return std::nullopt;
        if (!tap_ref(ui_.tool_move_btn, 0.16)) return std::nullopt;
        auto clean = capture_norm();
        (void)tap_ref(restore_tool_btn, 0.16);
        return clean;
    }

    // 零地面触控隐藏绿色预览光标：切至底部「移动物品 (343,659)」瞬间移除地面绿框（同时完整保留材质金框），
    // 截清无遮挡裸砖帧后再切回「铺设道路 (79,659)」，从物理上彻底杜绝任何框外停泊杂砖或异色覆盖！
    std::optional<Image> capture_without_road_cursor() {
        return capture_without_active_cursor(ui_.tool_pave_btn);
    }

    void clear_road_preview_cursor() {
        if (ctx_.should_stop()) return;
        (void)tap_ref(ui_.tool_move_btn, 0.14);
        (void)tap_ref(ui_.tool_pave_btn, 0.14);
    }

    bool ensure_cell_in_safe_viewport(WorldCell cell,
                                      int brush_size,
                                      BlueprintLiveRunResult& res,
                                      bool allow_ground_resnap = true,
                                      int build_level = std::numeric_limits<int>::min(),
                                      bool is_vertex_grid = false,
                                      int max_pan_iters = 48) {
        const int eff_level =
            (build_level == std::numeric_limits<int>::min()) ? calib_.reference_build_level : build_level;
        auto project_target = [&]() noexcept -> Point {
            return is_vertex_grid ? calib_.world_vertex_to_screen_at_level(cell, eff_level)
                                  : calib_.world_to_screen_at_level(cell, eff_level);
        };
        const Rect safe = calib_.safe_rect_for_brush(ui_.safe_viewport, brush_size, (brush_size == 3) ? 4 : 16);
        if (rect_contains(safe, project_target())) {
            return true;
        }
        // 首次真正需要移镜时才执行左摇杆双时长标定（此时中心区已铺出高对比度路砖作为稳定地标！）
        if (!calib_.pan_joystick_calibrated) {
            calibrate_pan_joystick(res, allow_ground_resnap);
            if (rect_contains(safe, project_target())) {
                return true;
            }
        }

        const double target_cx = static_cast<double>(safe.x) + safe.w * 0.5;
        const double target_cy = static_cast<double>(safe.y) + safe.h * 0.5;
        int consecutive_zero_motion = 0;
        // 跨重试保留零位移基线帧：防止偶发渲染卡顿导致上一次摇杆移镜在 sleep 后才迟到落位、
        // 下一轮新抓 before 丢弃原始基线而凭空丢失 +1.2 格追踪（根治 MuMu v4 #40 ZERO_MOTION 整列东偏！）
        std::optional<OrthoPatch> zero_motion_origin_ortho;

        for (int iter = 0; iter < max_pan_iters && !ctx_.should_stop(); ++iter) {
            const Point cur_pt = project_target();
            if (rect_contains(safe, cur_pt)) break;

            const double want_cam_dx = static_cast<double>(cur_pt.x) - target_cx;
            const double want_cam_dy = static_cast<double>(cur_pt.y) - target_cy;
            const double dist = std::hypot(want_cam_dx, want_cam_dy);
            if (dist < 10.0) break;

            const double ux = want_cam_dx / dist;
            const double uy = want_cam_dy / dist;
            const double speed = std::max(60.0, std::hypot(ux * calib_.pan_px_per_sec_x, uy * calib_.pan_px_per_sec_y));
            const double bias = std::abs(ux) * calib_.pan_bias_px_x + std::abs(uy) * calib_.pan_bias_px_y;
            // 单步限幅 <= 95px (X) / <= 80px (Y)（~1.25 格），稳落单应正射 ±3.0 格与全局马赛克闭环窗口内
            const double max_step = (std::abs(uy) > std::abs(ux)) ? 80.0 : 95.0;
            const double step_px = std::min(dist, max_step);
            const double raw_hold_s = (step_px - bias) / speed;
            const int hold_ms = std::clamp(static_cast<int>(std::lround(raw_hold_s * 1000.0)), 90, 520);

            auto before = capture_norm();
            if (!before) return false;
            const OrthoPatch before_ortho = warp_frame_to_ortho(before->view(), calib_, eff_level);
            if (zero_motion_origin_ortho.has_value() && before_ortho.valid_px >= 420) {
                const OrthoShiftResult pre_m = correlate_ortho_patches(*zero_motion_origin_ortho, before_ortho, 32, 24);
                const double pre_mag = std::hypot(pre_m.d_cam_gx, pre_m.d_cam_gz);
                if (pre_m.valid && pre_mag > 0.22 && pre_m.r1 >= 0.65 && (pre_m.r1 - pre_m.r2) >= 0.06) {
                    apply_world_camera_delta(pre_m.d_cam_gx, pre_m.d_cam_gz);
                    ctx_.emit_level_log(common::LogLevel::Debug,
                                        "[BP_PAN] LATE_PRE_PAN_SYNC ortho=(" +
                                        std::to_string(pre_m.d_cam_gx).substr(0, 5) + "," +
                                        std::to_string(pre_m.d_cam_gz).substr(0, 5) + ") r1=" +
                                        std::to_string(pre_m.r1).substr(0, 5) + " r2=" +
                                        std::to_string(pre_m.r2).substr(0, 5) + " cam=(" +
                                        std::to_string(calib_.cam_anchor_gx).substr(0, 6) + "," +
                                        std::to_string(calib_.cam_anchor_gz).substr(0, 6) + ")");
                    zero_motion_origin_ortho.reset();
                    consecutive_zero_motion = 0;
                    continue;
                }
            }
            if (!hold_pan_joystick(ux, uy, hold_ms)) return false;
            ++res.camera_pans;
            auto after = capture_norm();
            if (!after) return false;

            const double hold_s = static_cast<double>(hold_ms) / 1000.0;
            const double expected_dx = -ux * std::max(10.0, calib_.pan_px_per_sec_x * hold_s + calib_.pan_bias_px_x);
            const double expected_dy = -uy * std::max(10.0, calib_.pan_px_per_sec_y * hold_s + calib_.pan_bias_px_y);
            const double exp_d_gx = -expected_dx / std::max(10.0, calib_.cell_w_px);
            const double exp_d_gz = +expected_dy / std::max(10.0, calib_.cell_h_px);
            const double exp_cells_mag = std::hypot(exp_d_gx, exp_d_gz);

            // 三态零位移守卫：使用去绿/红预览框 + 远景非周期参照带 + 5x5 高通 ZNCC 反周期检验。
            // - CaptureStale / ConfirmedStationary：确凿零位移或帧缓冲延迟（彻底穿透 3x3 绿框跳位），进入延迟复核；
            // - ConfirmedMoving：全面否决 ZERO_MOTION，绝不在纯雪/周期砖真移镜时触发假静止连环退步；
            // - Unobservable：纯雪地或严格周期砖盲区绝不因裸 MAD < 2.8/3.2 误判静止，仅在非周期正射明确锁定唯一零峰时拦截。
            common::MotionObservabilityConfig bp_pan_cfg{};
            bp_pan_cfg.preset = common::MotionMaskPreset::BlueprintBuild;
            bp_pan_cfg.enable_far_band = true;
            const common::MotionEvidence pan_me =
                common::evaluate_motion_evidence(before->view(), after->view(), {}, bp_pan_cfg);
            const double ground_mad = compute_patch_mad(before->view(), after->view(), Rect{300, 145, 680, 250});
            const OrthoPatch after_ortho = warp_frame_to_ortho(after->view(), calib_, eff_level);
            if (before_ortho.valid_px < 420 || after_ortho.valid_px < 420) {
                ctx_.emit_level_log(common::LogLevel::Debug,
                                    "[BP_PAN] ms=" + std::to_string(hold_ms) +
                                    " invalid_ortho_frame b_px=" + std::to_string(before_ortho.valid_px) +
                                    " a_px=" + std::to_string(after_ortho.valid_px) + " skip_update");
                if (++consecutive_zero_motion >= 3) break;
                sleep_s(0.25);
                continue;
            }

            // 迟到移镜复核器：判定零位移后先静待 320ms 再对照零位移前原始基线帧重算正射位移；
            // 若该次摇杆移镜仅因帧缓冲卡顿迟到，立刻吸收真实位移并跳过重复推杆，彻底杜绝丢帧偏移！
            auto try_recover_delayed_motion = [&](const char* tag) -> bool {
                const OrthoPatch& ref_ortho =
                    zero_motion_origin_ortho.has_value() ? *zero_motion_origin_ortho : before_ortho;
                sleep_s(0.32);
                auto settled = capture_norm();
                if (!settled) return false;
                const OrthoPatch settled_ortho = warp_frame_to_ortho(settled->view(), calib_, eff_level);
                if (settled_ortho.valid_px < 420) return false;
                const OrthoShiftResult sm = correlate_ortho_patches(ref_ortho, settled_ortho, 32, 24);
                const double sm_mag = std::hypot(sm.d_cam_gx, sm.d_cam_gz);
                const double sm_zmad = compute_ortho_zero_mad(ref_ortho, settled_ortho);
                const double sm_err = std::hypot(sm.d_cam_gx - exp_d_gx, sm.d_cam_gz - exp_d_gz);
                const double sm_dot = sm.d_cam_gx * exp_d_gx + sm.d_cam_gz * exp_d_gz;
                const double sm_cos =
                    (sm_mag > 1e-6 && exp_cells_mag > 1e-6) ? (sm_dot / (sm_mag * exp_cells_mag)) : 0.0;
                const bool sm_dir_ok =
                    (exp_cells_mag < 0.45) ? (sm_dot > 0.0) : (sm_err > 0.65 ? (sm_cos >= 0.86) : (sm_cos >= 0.70));
                const bool sm_peak_ok =
                    sm.valid && sm_dir_ok &&
                    (sm_zmad >= 4.0 || sm_mag >= 0.25) &&
                    ((sm_err > 0.65)
                         ? (sm.r1 >= 0.78 && (sm.r1 - sm.r2) >= 0.08)
                         : (ortho_peak_distinct(sm.r1, sm.r2, 0.72, 0.03) ||
                            ortho_peak_distinct(sm.r1, sm.r2, 0.54, 0.07) ||
                            (sm_err <= 0.42 && sm.r1 >= 0.40 && (sm.r1 - sm.r2) >= 0.16)));
                if (sm_peak_ok && sm_dot > 0.0 &&
                    is_valid_ortho_pan_step_magnitude(
                        sm_mag, exp_cells_mag, sm_err, sm.r1, sm.r2, sm_cos, calib_.pan_joystick_calibrated)) {
                    apply_world_camera_delta(sm.d_cam_gx, sm.d_cam_gz);
                    ctx_.emit_level_log(common::LogLevel::Debug,
                                        std::string("[BP_PAN] DELAYED_MOTION_RECOVERED(") + tag + ") ms=" +
                                        std::to_string(hold_ms) + " ortho=(" +
                                        std::to_string(sm.d_cam_gx).substr(0, 5) + "," +
                                        std::to_string(sm.d_cam_gz).substr(0, 5) + ") r1=" +
                                        std::to_string(sm.r1).substr(0, 5) + " r2=" +
                                        std::to_string(sm.r2).substr(0, 5) + " cam=(" +
                                        std::to_string(calib_.cam_anchor_gx).substr(0, 6) + "," +
                                        std::to_string(calib_.cam_anchor_gz).substr(0, 6) + ")");
                    zero_motion_origin_ortho.reset();
                    consecutive_zero_motion = 0;
                    const bool sm_tight = ortho_peak_distinct(sm.r1, sm.r2, 0.72, 0.04) && sm_err <= 0.45;
                    if (!terrain_3d_modified_ && !try_mosaic_loop_closure(settled_ortho, res, sm_tight) && sm_tight) {
                        mosaic_.stamp(settled_ortho, calib_.cam_anchor_gx, calib_.cam_anchor_gz);
                    }
                    return true;
                }
                if (!zero_motion_origin_ortho.has_value()) {
                    zero_motion_origin_ortho = before_ortho;
                }
                return false;
            };

            const OrthoShiftResult ortho_m = correlate_ortho_patches(before_ortho, after_ortho, 32, 24);
            const double ortho_mag = std::hypot(ortho_m.d_cam_gx, ortho_m.d_cam_gz);
            const double ortho_zmad = compute_ortho_zero_mad(before_ortho, after_ortho);
            const bool zero_motion_confirmed =
                (pan_me.verdict == common::MotionVerdict::CaptureStale) ||
                (pan_me.verdict == common::MotionVerdict::ConfirmedStationary) ||
                (pan_me.verdict == common::MotionVerdict::Unobservable && !pan_me.periodic_ambiguous &&
                 ortho_zmad < 6.8 && ortho_m.valid &&
                 is_ortho_zero_motion_dominant(ortho_m.d_cam_gx, ortho_m.d_cam_gz, ortho_m.r1, ortho_m.r2));
            if (zero_motion_confirmed) {
                ctx_.emit_level_log(common::LogLevel::Debug,
                                    "[BP_PAN] ms=" + std::to_string(hold_ms) +
                                    " ZERO_MOTION mad=" + std::to_string(ground_mad).substr(0, 4) +
                                    " zmad=" + std::to_string(ortho_zmad).substr(0, 4) +
                                    " mv=" + std::to_string(static_cast<int>(pan_me.verdict)) +
                                    " ortho=(" + std::to_string(ortho_m.d_cam_gx).substr(0, 5) + "," +
                                    std::to_string(ortho_m.d_cam_gz).substr(0, 5) + ") r1=" +
                                    std::to_string(ortho_m.r1).substr(0, 5) + " r2=" +
                                    std::to_string(ortho_m.r2).substr(0, 5) + " retry=" +
                                    std::to_string(consecutive_zero_motion + 1));
                if (try_recover_delayed_motion("confirmed")) {
                    continue;
                }
                if (++consecutive_zero_motion >= 3) break;
                continue;
            }
            consecutive_zero_motion = 0;

            // 主追踪：单应正射全地面 BGR 零均值归一化互相关（免疫 3D 透视缩放、2.5° 偏航及光标跳变）
            bool used_ortho = false;
            bool high_conf_step = false;
            const double step_exp_err = std::hypot(ortho_m.d_cam_gx - exp_d_gx, ortho_m.d_cam_gz - exp_d_gz);
            const double dot_c = ortho_m.d_cam_gx * exp_d_gx + ortho_m.d_cam_gz * exp_d_gz;
            const double cos_theta =
                (ortho_mag > 1e-6 && exp_cells_mag > 1e-6) ? (dot_c / (ortho_mag * exp_cells_mag)) : 0.0;
            // 方向锥防周期混叠守卫：摇杆推杆方向误差（含 X/Y 速度比偏差）绝不超过 30°；
            // 当正射偏离预期 >0.65 格时，必须与推杆方向高度共线（cos>=0.86），彻底阻断周期砖列 ±1 格侧跳别名！
            const bool dir_consistent =
                (exp_cells_mag < 0.45) ? (dot_c > 0.0)
                                       : (step_exp_err > 0.65 ? (cos_theta >= 0.86) : (cos_theta >= 0.70));
            const bool ortho_peak_ok =
                ortho_m.valid &&
                dir_consistent &&
                ((step_exp_err > 0.65)
                     ? (ortho_m.r1 >= 0.78 && (ortho_m.r1 - ortho_m.r2) >= 0.08)
                     : (ortho_peak_distinct(ortho_m.r1, ortho_m.r2, 0.75, 0.03) ||
                        ortho_peak_distinct(ortho_m.r1, ortho_m.r2, 0.56, 0.07) ||
                        (step_exp_err <= 0.42 && ortho_m.r1 >= 0.40 && (ortho_m.r1 - ortho_m.r2) >= 0.18)));
            if (ortho_peak_ok) {
                if (dot_c > 0.0 &&
                    is_valid_ortho_pan_step_magnitude(
                        ortho_mag, exp_cells_mag, step_exp_err, ortho_m.r1, ortho_m.r2, cos_theta,
                        calib_.pan_joystick_calibrated)) {
                    apply_world_camera_delta(ortho_m.d_cam_gx, ortho_m.d_cam_gz);
                    used_ortho = true;
                    high_conf_step = ortho_peak_distinct(ortho_m.r1, ortho_m.r2, 0.72, 0.04);
                    // 在线速度自适应修正：仅在极高独特性（r1>=0.85 且旁瓣差距>=0.15）下平滑收敛，杜绝周期砖块混叠污染已标定速度
                    if (high_conf_step && ortho_m.r1 >= 0.85 && (ortho_m.r1 - ortho_m.r2) >= 0.15 && hold_ms >= 150) {
                        const double eff_t = std::max(0.08, hold_s - 0.03);
                        if (std::abs(ux) >= 0.88 && std::abs(ortho_m.d_cam_gx) >= 0.35) {
                            const double obs_vx = std::clamp(
                                (std::abs(ortho_m.d_cam_gx) * calib_.cell_w_px - calib_.pan_bias_px_x) / eff_t,
                                80.0, 680.0);
                            if (std::abs(obs_vx - calib_.pan_px_per_sec_x) > 0.20 * calib_.pan_px_per_sec_x) {
                                calib_.pan_px_per_sec_x = 0.65 * calib_.pan_px_per_sec_x + 0.35 * obs_vx;
                            }
                        } else if (std::abs(uy) >= 0.88 && std::abs(ortho_m.d_cam_gz) >= 0.35) {
                            const double obs_vy = std::clamp(
                                (std::abs(ortho_m.d_cam_gz) * calib_.cell_h_px - calib_.pan_bias_px_y) / eff_t,
                                70.0, 680.0);
                            if (std::abs(obs_vy - calib_.pan_px_per_sec_y) > 0.20 * calib_.pan_px_per_sec_y) {
                                calib_.pan_px_per_sec_y = 0.65 * calib_.pan_px_per_sec_y + 0.35 * obs_vy;
                            }
                        }
                    }
                }
            }
            ctx_.emit_level_log(common::LogLevel::Debug,
                                "[BP_PAN] ms=" + std::to_string(hold_ms) +
                                " exp=(" + std::to_string(exp_d_gx).substr(0, 5) + "," +
                                std::to_string(exp_d_gz).substr(0, 5) + ") ortho=(" +
                                std::to_string(ortho_m.d_cam_gx).substr(0, 5) + "," +
                                std::to_string(ortho_m.d_cam_gz).substr(0, 5) + ") r1=" +
                                std::to_string(ortho_m.r1).substr(0, 5) + " r2=" +
                                std::to_string(ortho_m.r2).substr(0, 5) + " used=" + std::to_string(used_ortho ? 1 : 0) +
                                " cam=(" + std::to_string(calib_.cam_anchor_gx).substr(0, 6) + "," +
                                std::to_string(calib_.cam_anchor_gz).substr(0, 6) + ")");

            if (!used_ortho) {
                // 全图正射零位移主峰优先拦截：仅在运动引擎未确认真移动且非周期混叠时生效，
                // 既防止周期路砖上的次级模板匹配误吸 ±1 邻格，也防止纯雪/远景已动的真移镜被误拦！
                const bool allow_ortho_zero_veto =
                    (pan_me.verdict != common::MotionVerdict::ConfirmedMoving) && !pan_me.periodic_ambiguous;
                if (allow_ortho_zero_veto && ortho_m.valid &&
                    is_ortho_zero_motion_dominant(ortho_m.d_cam_gx, ortho_m.d_cam_gz, ortho_m.r1, ortho_m.r2)) {
                    ctx_.emit_level_log(common::LogLevel::Debug,
                                        "[BP_PAN] ms=" + std::to_string(hold_ms) +
                                        " ZERO_MOTION_ORTHO zmad=" + std::to_string(ortho_zmad).substr(0, 4) +
                                        " r1=" + std::to_string(ortho_m.r1).substr(0, 5) +
                                        " r2=" + std::to_string(ortho_m.r2).substr(0, 5) +
                                        " retry=" + std::to_string(consecutive_zero_motion + 1));
                    if (try_recover_delayed_motion("ortho")) {
                        continue;
                    }
                    if (++consecutive_zero_motion >= 3) break;
                    continue;
                }
                const auto measured = measure_camera_shift_px(before->view(), after->view());
                const double expected_mag = std::hypot(expected_dx, expected_dy);
                bool accept_measured = false;
                if (measured.has_value()) {
                    const double dot = measured->first * expected_dx + measured->second * expected_dy;
                    const double meas_mag = std::hypot(measured->first, measured->second);
                    const bool basic_ok =
                        (dot > 0.0 && meas_mag >= 0.25 * expected_mag && meas_mag <= 2.4 * std::max(36.0, expected_mag));
                    if (basic_ok) {
                        if (calib_.pan_joystick_calibrated) {
                            const double err_x = std::abs(measured->first - expected_dx);
                            const double err_y = std::abs(measured->second - expected_dy);
                            if (err_x <= 0.48 * calib_.cell_w_px && err_y <= 0.48 * calib_.cell_h_px) {
                                accept_measured = true;
                            }
                        } else {
                            accept_measured = true;
                        }
                    }
                }
                if (accept_measured) {
                    apply_measured_pan_shift(measured->first, measured->second);
                } else if (allow_ortho_zero_veto &&
                           pan_me.verdict != common::MotionVerdict::Unobservable &&
                           ortho_m.valid && ortho_mag <= 0.14 && ortho_m.r1 >= 0.58) {
                    // 双检测器零位移共识兜底：仅在非不可观测、非周期混叠且未确认移动时拦截，
                    // 彻底放行纯雪地/周期砖平滑开环步进，同时保留静止场景防漂移能力。
                    ctx_.emit_level_log(common::LogLevel::Debug,
                                        "[BP_PAN] ms=" + std::to_string(hold_ms) +
                                        " ZERO_MOTION_DUAL zmad=" + std::to_string(ortho_zmad).substr(0, 4) +
                                        " r1=" + std::to_string(ortho_m.r1).substr(0, 5) +
                                        " retry=" + std::to_string(consecutive_zero_motion + 1));
                    if (try_recover_delayed_motion("dual")) {
                        continue;
                    }
                    if (++consecutive_zero_motion >= 3) break;
                    continue;
                } else {
                    apply_measured_pan_shift(expected_dx, expected_dy);
                }
            }
            zero_motion_origin_ortho.reset();

            // 闭环重定位（Zero-Drift SLAM）：仅当步进正射与预期高度吻合（偏差<=0.45格）且高置信时启用紧门禁阻断远处鬼影跳变；
            // 若发生周期混叠或开环回退，则开放宽门禁让全局马赛克立刻拉回真实格位，且绝不在低置信步进后污染马赛克！
            const bool tight_slam = used_ortho && high_conf_step && step_exp_err <= 0.45;
            if (!terrain_3d_modified_ && !try_mosaic_loop_closure(after_ortho, res, tight_slam) && tight_slam) {
                mosaic_.stamp(after_ortho, calib_.cam_anchor_gx, calib_.cam_anchor_gz);
            }
        }
        return rect_contains(safe, project_target());
    }

    static bool is_likely_bare_snow_patch(const ImageView& frame, const Rect& roi) noexcept {
        if (frame.empty() || frame.channels() < 3) return false;
        const Rect r = roi.clamped(frame.width(), frame.height());
        if (r.w < 8 || r.h < 8) return false;
        // 仅取足迹中心 50% 核区均值，避开相邻已铺砖边沿干扰
        const int x0 = r.x + r.w / 4;
        const int x1 = r.x + (r.w * 3) / 4;
        const int y0 = r.y + r.h / 4;
        const int y1 = r.y + (r.h * 3) / 4;
        double sb = 0.0, sg = 0.0, sr = 0.0;
        std::size_t cnt = 0u;
        const int ch = frame.channels();
        for (int y = y0; y < y1; ++y) {
            const std::uint8_t* row = frame.row(y);
            for (int x = x0; x < x1; ++x) {
                const std::uint8_t* p = row + x * ch;
                sb += p[0];
                sg += p[1];
                sr += p[2];
                ++cnt;
            }
        }
        if (cnt == 0u) return false;
        const double mb = sb / static_cast<double>(cnt);
        const double mg = sg / static_cast<double>(cnt);
        const double mr = sr / static_cast<double>(cnt);
        // MuMu 实机裸雪地为高亮冷蓝白 (B>=195, G>=160, B-R>=22)；合成测试裸雪地为高亮冷灰白 (B>=195, G>=190, R>=185, B-R>=6)
        const bool mumu_snow = (mb >= 195.0 && mg >= 160.0 && (mb - mr) >= 22.0);
        const bool synth_snow = (mb >= 195.0 && mg >= 190.0 && mr >= 185.0 && (mb - mr) >= 6.0);
        return mumu_snow || synth_snow;
    }

    bool execute_single_stamp(Point pt,
                              int brush_size,
                              WorldCell target_cell,
                              BlueprintLiveRunResult& res,
                              int build_level = std::numeric_limits<int>::min()) {
        const int eff_level =
            (build_level == std::numeric_limits<int>::min()) ? calib_.reference_build_level : build_level;
        auto before = capture_norm();
        if (!before) return false;
        const bool save_was_lit = is_right_action_button_lit(before->view(), ui_.save_btn, ui_.right_btn_radius);

        // 第 1 步：只有当现有绿框中心严格对齐目标格中心（偏差 <= 0.35 格）时才跳过首点；否则必先单击移光标探测，杜绝误吸邻格绿框！
        auto probe_frame = before;
        PreviewProbeResult probe = probe_road_preview_box(
            before->view(), pt,
            static_cast<int>(std::lround(calib_.cell_w_px * (brush_size == 3 ? 1.6 : 0.75))),
            static_cast<int>(std::lround(calib_.cell_h_px * (brush_size == 3 ? 1.6 : 0.75))));
        const int max_center_dx = std::max(10, static_cast<int>(std::lround(calib_.cell_w_px * 0.35)));
        const int max_center_dy = std::max(8, static_cast<int>(std::lround(calib_.cell_h_px * 0.35)));
        const bool already_on_target =
            (probe.blocked || (probe.found && probe.green_pixels >= 380)) &&
            std::abs(probe.center.x - pt.x) <= max_center_dx &&
            std::abs(probe.center.y - pt.y) <= max_center_dy;
        if (!already_on_target) {
            if (!tap_ref(pt, 0.25)) return false;
            res.zero_touch_guaranteed = false;
            probe_frame = capture_norm();
            if (!probe_frame) return false;
            probe = probe_road_preview_box(
                probe_frame->view(), pt,
                static_cast<int>(std::lround(calib_.cell_w_px * (brush_size == 3 ? 2.0 : 1.3))),
                static_cast<int>(std::lround(calib_.cell_h_px * (brush_size == 3 ? 2.0 : 1.3))));
        }
        if (probe.blocked) {
            return false;
        }
        // 零额外地面触控亚像素格相闭环：参考层要求 >=380px，1层/3层路面要求高置信真实光标 >=650px（远高于草顶 141..209px 噪声）！
        const int min_resnap_px = (eff_level == calib_.reference_build_level) ? 380 : 650;
        if (brush_size == 1 && probe.found && probe.green_pixels >= min_resnap_px) {
            if (calib_.has_homography) {
                if (const auto obs_rel = calib_.screen_to_world_rel_at_level(probe.center.x, probe.center.y, eff_level);
                    obs_rel.has_value()) {
                    const double exp_rel_gx = static_cast<double>(target_cell.gx) - calib_.cam_anchor_gx;
                    const double exp_rel_gz = static_cast<double>(target_cell.gz) - calib_.cam_anchor_gz;
                    const double err_gx = obs_rel->first - exp_rel_gx;
                    const double err_gz = obs_rel->second - exp_rel_gz;
                    const double max_snap = (eff_level == calib_.reference_build_level) ? 0.30 : 0.26;
                    if (std::abs(err_gx) <= max_snap && std::abs(err_gz) <= max_snap) {
                        calib_.cam_anchor_gx -= err_gx;
                        calib_.cam_anchor_gz -= err_gz;
                        const Point a_pt = calib_.world_to_screen(calib_.anchor_cell);
                        calib_.anchor_px_x = static_cast<double>(a_pt.x);
                        calib_.anchor_px_y = static_cast<double>(a_pt.y);
                        ++res.grid_phase_resnaps;
                    }
                }
            } else {
                const double rx = static_cast<double>(probe.center.x - pt.x);
                const double ry = static_cast<double>(probe.center.y - pt.y);
                if (std::abs(rx) <= 0.30 * calib_.cell_w_px && std::abs(ry) <= 0.30 * calib_.cell_h_px) {
                    calib_.anchor_px_x += rx;
                    calib_.anchor_px_y += ry;
                    ++res.grid_phase_resnaps;
                }
            }
        }
        const bool snapped_on_target =
            probe.found &&
            std::abs(probe.center.x - pt.x) <= static_cast<int>(std::lround(calib_.cell_w_px * 0.45)) &&
            std::abs(probe.center.y - pt.y) <= static_cast<int>(std::lround(calib_.cell_h_px * 0.45));
        const Point commit_pt = snapped_on_target ? probe.center : pt;

        // 第 2 步：二次点击绿框中心（实机单击已落砖时对同格同材完全幂等；对偶发漏点或需双击环境保底 100% 实心落砖）
        if (!tap_ref(commit_pt, 0.28)) return false;

        // 第 3 步：零地面触控切换「移动物品 -> 铺设道路」清掉绿色光标，抓取完全无遮挡裸砖帧做 MAD/裸雪地/马赛克校验
        auto after = capture_without_road_cursor();
        if (!after) return false;

        const double stamp_half = (brush_size == 3) ? 1.85 : 0.85;
        auto update_mosaic_after_pave = [&](const ImageView& verified_frame) {
            if (mosaic_.ready() && !terrain_3d_modified_) {
                mosaic_.stamp(warp_frame_to_ortho(verified_frame, calib_),
                              calib_.cam_anchor_gx, calib_.cam_anchor_gz, target_cell, stamp_half);
            }
        };

        const int half_w = std::max(12, static_cast<int>(std::lround(calib_.cell_w_px * 0.45 * brush_size)));
        const int half_h = std::max(10, static_cast<int>(std::lround(calib_.cell_h_px * 0.45 * brush_size)));
        const Rect footprint{commit_pt.x - half_w, commit_pt.y - half_h, half_w * 2, half_h * 2};
        double mad = compute_patch_mad(before->view(), after->view(), footprint);
        bool save_now_lit = is_right_action_button_lit(after->view(), ui_.save_btn, ui_.right_btn_radius);
        bool undo_now_lit = is_right_action_button_lit(after->view(), ui_.undo_btn, ui_.right_btn_radius);

        const bool after_is_bare_snow = is_likely_bare_snow_patch(after->view(), footprint);
        if (!after_is_bare_snow && (mad >= 2.2 || (!save_was_lit && (save_now_lit || undo_now_lit)))) {
            update_mosaic_after_pave(after->view());
            return true;
        }
        if (probe.found) {
            if (!tap_ref(commit_pt, 0.25)) return false;
            if (!tap_ref(commit_pt, 0.28)) return false;
            auto retry_after = capture_without_road_cursor();
            if (!retry_after) return false;
            mad = compute_patch_mad(before->view(), retry_after->view(), footprint);
            save_now_lit = is_right_action_button_lit(retry_after->view(), ui_.save_btn, ui_.right_btn_radius);
            undo_now_lit = is_right_action_button_lit(retry_after->view(), ui_.undo_btn, ui_.right_btn_radius);
            const bool retry_is_bare_snow = is_likely_bare_snow_patch(retry_after->view(), footprint);
            if (!retry_is_bare_snow && (mad >= 2.2 || (!save_was_lit && (save_now_lit || undo_now_lit)))) {
                update_mosaic_after_pave(retry_after->view());
                return true;
            }
            // 同材质幂等覆铺守卫：仅当足迹已明确非裸雪地（已有同款路砖覆盖）且绿框移开显著时才认可幂等，
            // 严禁把未落砖的裸雪地谎报为 VERIFIED！
            const double cursor_cleared_mad = compute_patch_mad(probe_frame->view(), retry_after->view(), footprint);
            if (cursor_cleared_mad >= 5.0 && !retry_is_bare_snow) {
                update_mosaic_after_pave(retry_after->view());
                return true;
            }
        }
        return false;
    }

    // Tab #3「山体」与 Tab #4「河流」单次单击实机落笔执行器：
    // MuMu 实机已证实山体 +/- 与河流 +/- 均为「单击即生效」（绝不可盲目双击，否则一次升降两层！），
    // 点击瞄准 from_level 视差位置，落笔后做红框阻挡校验并零地面触控切换「移动物品」验明实变。
    // 注意：山体/河流阶段绝不用 3D 绿框反向改写 cam_anchor（防草顶高光与经验视差微差累积漂移）。
    bool execute_single_terrain_or_water_tap(Point tap_pt,
                                             int brush_size,
                                             WorldCell target_cell,
                                             int to_level,
                                             Point active_tool_btn,
                                             bool is_elevation_tab,
                                             BlueprintLiveRunResult& res) {
        auto before = capture_norm();
        if (!before) return false;
        const bool save_was_lit = is_right_action_button_lit(before->view(), ui_.save_btn, ui_.right_btn_radius);

        if (!tap_ref(tap_pt, 0.32)) return false;
        res.zero_touch_guaranteed = false;
        auto probe_frame = capture_norm();
        if (!probe_frame) return false;

        const Point post_expected_pt = calib_.world_vertex_to_screen_at_level(target_cell, to_level);
        const PreviewProbeResult probe = probe_road_preview_box(
            probe_frame->view(), post_expected_pt,
            static_cast<int>(std::lround(calib_.cell_w_px * (brush_size == 3 ? 2.0 : 1.15))),
            static_cast<int>(std::lround(calib_.cell_h_px * (brush_size == 3 ? 2.0 : 1.15))));
        if (probe.blocked) {
            return false;
        }

        auto after = capture_without_active_cursor(active_tool_btn);
        if (!after) return false;
        const int half_w = std::max(14, static_cast<int>(std::lround(calib_.cell_w_px * 0.45 * brush_size)));
        const int half_h = std::max(12, static_cast<int>(std::lround(calib_.cell_h_px * 0.45 * brush_size)));
        const Rect footprint{post_expected_pt.x - half_w, post_expected_pt.y - half_h, half_w * 2, half_h * 2};
        const double mad = compute_patch_mad(before->view(), after->view(), footprint);
        const bool save_now_lit = is_right_action_button_lit(after->view(), ui_.save_btn, ui_.right_btn_radius);
        const bool undo_now_lit = is_right_action_button_lit(after->view(), ui_.undo_btn, ui_.right_btn_radius);
        const bool changed = (mad >= 1.8) ||
                             (!save_was_lit && (save_now_lit || undo_now_lit)) ||
                             (probe.found && probe.green_pixels >= 380 && mad >= 0.8);
        if (changed) {
            if (is_elevation_tab) {
                terrain_3d_modified_ = true;
            } else if (mosaic_.ready() && !terrain_3d_modified_) {
                const double stamp_half = (brush_size == 3) ? 1.85 : 0.85;
                mosaic_.stamp(warp_frame_to_ortho(after->view(), calib_),
                              calib_.cam_anchor_gx, calib_.cam_anchor_gz, target_cell, stamp_half);
            }
        }
        return changed;
    }

    void record_cells_state(const std::vector<WorldCell>& cells,
                            const std::string& target_id,
                            const std::string& material_tag,
                            std::string_view state,
                            std::vector<LiveJournalEntry>& journal,
                            std::set<JournalKey>& verified_keys,
                            bool& journal_dirty) {
        const std::int64_t ts = now_epoch_ms();
        for (const auto& wc : cells) {
            LiveJournalEntry entry{};
            entry.blueprint_id = b0_.blueprint_id;
            entry.revision = b0_.revision;
            entry.target_id = target_id;
            entry.gx = wc.gx;
            entry.gz = wc.gz;
            entry.state = std::string(state);
            entry.material_id = material_tag;
            entry.updated_at_ms = ts;
            const JournalKey key = make_journal_key(entry);
            bool replaced = false;
            for (auto& existing : journal) {
                if (make_journal_key(existing) == key) {
                    existing = entry;
                    replaced = true;
                    break;
                }
            }
            if (!replaced) journal.push_back(std::move(entry));
            if (state == "VERIFIED") verified_keys.insert(key);
            journal_dirty = true;
        }
    }

    bool cells_already_verified(const std::vector<WorldCell>& cells,
                                const std::string& target_id,
                                const std::set<JournalKey>& verified_keys) const {
        if (cells.empty()) return false;
        for (const auto& wc : cells) {
            if (verified_keys.count(JournalKey{b0_.blueprint_id, b0_.revision, target_id, wc.gx, wc.gz}) == 0u) {
                return false;
            }
        }
        return true;
    }

    struct LiveOpenAreaSnapshot {
        std::vector<WorldCell> cells;
        std::vector<std::pair<WorldCell, float>> nvdb_heights;
        std::uint64_t mtime_ticks = 0u;
        std::uint64_t file_size = 0u;
        std::uint64_t oa_fnv1a64 = 0u;
        std::uint64_t nav_mtime_ticks = 0u;
        std::uint64_t nav_fnv1a64 = 0u;
        std::string path_str;
    };

    static std::uint64_t fnv1a64_bytes(const std::vector<std::uint8_t>& bytes) noexcept {
        std::uint64_t h = 14695981039346656037ULL;
        for (const std::uint8_t b : bytes) {
            h ^= static_cast<std::uint64_t>(b);
            h *= 1099511628211ULL;
        }
        return h;
    }

    std::optional<LiveOpenAreaSnapshot> read_live_open_area_snapshot(std::optional<nav::bpp::MapKey>& io_key) const {
        const fs::path ov = resolve_overrides();
        if (ov.empty()) return std::nullopt;
        const fs::path probe_root = ov / "blueprints" / "snapshots" / "center_probe";
        std::error_code ec;
        fs::remove_all(probe_root, ec);
        fs::create_directories(probe_root, ec);
        // 每次轮询先调用 discover_scene_map_keys（内部在 Root Android 下特权同步全部 scene=2 的 .bin/.nav 至 probe_root），
        // 随后直接扫描直读候选根 + probe_root 中最新的 OpenArea.bin 与 Navmesh/*.nav，
        // 彻底避免保存退出星球建设后因游戏清理 Fishing/SeaCatchingArea 而被 6 层门禁拒收！
        (void)nav::bpp::discover_scene_map_keys(probe_root, /*scene=*/2);
        std::vector<fs::path> roots = nav::bpp::collect_candidate_cache_roots();
        roots.push_back(probe_root);
        const std::string eff_uid = nav::bpp::resolve_active_account_uid(probe_root);
        const std::optional<int> pref_map_id = io_key.has_value() ? std::optional<int>(io_key->map_id) : std::nullopt;
        const auto found = find_live_center_probe_cache_files(roots, /*scene=*/2, eff_uid, pref_map_id);
        if (!found.has_value() || found->open_area_path.empty()) {
            ctx_.emit_level_log(common::LogLevel::Debug,
                                "[BP_PROBE] no live OpenArea.bin found across " +
                                    std::to_string(roots.size()) + " candidate roots");
            return std::nullopt;
        }
        if (!io_key.has_value()) {
            io_key = nav::bpp::MapKey{found->scene, found->map_id};
        }
        const fs::path& oa_path = found->open_area_path;
        std::uint64_t mtime_ticks = 0u;
        std::uint64_t fsize = 0u;
        const auto ft = fs::last_write_time(oa_path, ec);
        if (!ec) {
            mtime_ticks = static_cast<std::uint64_t>(ft.time_since_epoch().count());
        }
        ec.clear();
        fsize = static_cast<std::uint64_t>(fs::file_size(oa_path, ec));
        std::ifstream ifs(oa_path, std::ios::binary);
        if (!ifs.is_open()) return std::nullopt;
        std::vector<std::uint8_t> bytes(
            (std::istreambuf_iterator<char>(ifs)), std::istreambuf_iterator<char>());
        const auto parsed = nav::bpp::parse_btid(bytes, &(*io_key));
        if (!parsed.ok() || parsed.value.empty()) return std::nullopt;
        LiveOpenAreaSnapshot out{};
        out.mtime_ticks = mtime_ticks;
        out.file_size = fsize;
        out.oa_fnv1a64 = fnv1a64_bytes(bytes);
        out.path_str = oa_path.filename().string();
        out.cells.reserve(parsed.value.size());
        for (const auto& c : parsed.value) {
            out.cells.push_back(WorldCell{static_cast<int>(c.gx), static_cast<int>(c.gz)});
        }
        // 同步解析实时刷新的 Navmesh/*.nav (NVDB) 3D 单元格高度，用于崖边/坑底等非 OpenArea 场景的 0 NPC 噪声兜底锁位！
        if (!found->navmesh_path.empty()) {
            ec.clear();
            const auto nft = fs::last_write_time(found->navmesh_path, ec);
            if (!ec) out.nav_mtime_ticks = static_cast<std::uint64_t>(nft.time_since_epoch().count());
            std::ifstream nifs(found->navmesh_path, std::ios::binary);
            if (nifs.is_open()) {
                std::vector<std::uint8_t> nbytes(
                    (std::istreambuf_iterator<char>(nifs)), std::istreambuf_iterator<char>());
                out.nav_fnv1a64 = fnv1a64_bytes(nbytes);
                const auto polys = nav::bpp::parse_nvdb(nbytes, 0, &(*io_key));
                if (polys.ok() && !polys.value.empty()) {
                    std::map<std::pair<int, int>, float> max_h;
                    for (const auto& poly : polys.value) {
                        if (poly.vertices.size() < 3u) continue;
                        double x0 = 1e9, x1 = -1e9, z0 = 1e9, z1 = -1e9, y_sum = 0.0;
                        for (const auto& v : poly.vertices) {
                            const double wx = nav::bpp::kWorldGridOriginGx + static_cast<double>(v[0]) / nav::bpp::kWorldGridMetersPerCell;
                            const double wz = nav::bpp::kWorldGridOriginGz + static_cast<double>(v[2]) / nav::bpp::kWorldGridMetersPerCell;
                            x0 = std::min(x0, wx); x1 = std::max(x1, wx);
                            z0 = std::min(z0, wz); z1 = std::max(z1, wz);
                            y_sum += static_cast<double>(v[1]);
                        }
                        const float y_avg = static_cast<float>(y_sum / static_cast<double>(poly.vertices.size()));
                        const int gx0 = static_cast<int>(std::floor(x0));
                        const int gx1 = static_cast<int>(std::floor(x1));
                        const int gz0 = static_cast<int>(std::floor(z0));
                        const int gz1 = static_cast<int>(std::floor(z1));
                        for (int gz = gz0; gz <= gz1; ++gz) {
                            for (int gx = gx0; gx <= gx1; ++gx) {
                                auto it = max_h.find({gx, gz});
                                if (it == max_h.end() || y_avg > it->second) max_h[{gx, gz}] = y_avg;
                            }
                        }
                    }
                    out.nvdb_heights.reserve(max_h.size());
                    for (const auto& [k, h] : max_h) {
                        out.nvdb_heights.push_back({WorldCell{k.first, k.second}, h});
                    }
                }
            }
        }
        return out;
    }

    // 实时地图缓存物理标识物中心锁位（OpenArea.bin 4x4 主判定 + Navmesh NVDB 3D 高度差/孔洞兜底）：
    // - global_mode=true：纯左摇杆飞镜模式，无需任何先验角色坐标！在入口视口放置 1 个临时山体标识物 -> 保存退出
    //   -> 事件驱动等待 OpenArea.bin/Navmesh 落盘刷新 -> 全岛唯一反推精确 0.000 格世界坐标 -> 重进原机位一键清除标识物！
    // - global_mode=false：保留原地图寻路微调纠偏兼容。
    bool localize_camera_via_physical_landmark(
        WorldCell& anchor_cell,
        bool global_mode,
        BlueprintLiveRunResult& res,
        const std::vector<std::tuple<double, double, int>>& flight_hops = {},
        int reenter_from_capsule = 2,
        int reenter_to_capsule = 2,
        std::optional<WorldCell> expected_target_hint = std::nullopt,
        std::optional<WorldCell>* out_deferred_landmark = nullptr,
        std::optional<OrthoPatch>* out_deferred_landmark_ortho = nullptr,
        std::pair<double, double>* out_deferred_landmark_cam = nullptr) {
        std::optional<nav::bpp::MapKey> active_key;
        const auto before_snap = read_live_open_area_snapshot(active_key);
        if (!before_snap.has_value() || before_snap->cells.empty()) {
            return false;
        }
        const auto& before_oa = before_snap->cells;

        if (!switch_planet_top_tab(PlanetTopTab::Terrain, res)) return false;
        if (!switch_brush_size(1, res)) return false;
        (void)tap_ref(ui_.tool_pave_btn, 0.28);

        // 在目标区安全视口内放置 1 个临时物理标定物（山体 +），作为中心坐标锚点！
        // 若跨岛粗飞镜落点恰触到岛屿外围黄线/海崖导致无法落山体，自动向内陆/四向微调 1 跳补放并把微调记入 replay_hops！
        std::vector<std::tuple<double, double, int>> replay_hops = flight_hops;
        const Rect safe1 = calib_.safe_rect_for_brush(ui_.safe_viewport, 1, 24);
        const std::array<Point, 7> probe_screen_cands = {{
            {640, 270}, {750, 270}, {530, 270}, {640, 200}, {640, 335}, {805, 210}, {475, 210}
        }};
        Point probe_pt{640, 270};
        bool probe_placed = false;
        auto try_place_probe_here = [&]() -> bool {
            for (const Point& cand_pt : probe_screen_cands) {
                if (!rect_contains(safe1, cand_pt)) continue;
                if (!tap_ref(cand_pt, 0.35)) continue;
                auto f = capture_norm();
                if (f && is_right_action_button_lit(f->view(), ui_.save_btn, ui_.right_btn_radius)) {
                    probe_pt = cand_pt;
                    return true;
                }
            }
            return false;
        };
        probe_placed = try_place_probe_here();
        if (!probe_placed && !replay_hops.empty() && !ctx_.should_stop()) {
            // 若粗飞镜落点触及海岸黄虚线禁建区，先朝岛屿中心 (416,208) 方向连续内拉 2 跳（约 8 格）迅速回到可建绿地！
            const double in_dx = static_cast<double>(nav::bpp::kWorldGridOriginGx - anchor_cell.gx);
            const double in_dz = static_cast<double>(nav::bpp::kWorldGridOriginGz - anchor_cell.gz);
            const double in_d = std::max(1.0, std::hypot(in_dx, in_dz));
            const double in_ux = in_dx / in_d;
            const double in_uy = -in_dz / in_d;
            const std::array<std::tuple<double, double, int>, 4> recover_hops = {{
                {in_ux, in_uy, 1100}, {in_ux, in_uy, 1100}, {0.0, 1.0, 950}, {1.0, 0.0, 950}
            }};
            for (const auto& [rux, ruy, rhms] : recover_hops) {
                if (ctx_.should_stop()) break;
                if (!hold_pan_joystick(rux, ruy, rhms)) break;
                replay_hops.emplace_back(rux, ruy, rhms);
                if (try_place_probe_here()) {
                    probe_placed = true;
                    break;
                }
            }
        }
        if (!probe_placed) {
            return false;
        }
        if (!commit_in_game_save(res)) return false;
        // 保存后、退出前抓拍一帧含物理标定物的顶视正射指纹，供重进飞镜回来「看到标定物」后做亚像素锁位！
        std::optional<OrthoPatch> pre_exit_ortho;
        if (!replay_hops.empty()) {
            if (auto f_pre = capture_norm(); f_pre.has_value()) {
                pre_exit_ortho = warp_frame_to_ortho(f_pre->view(), calib_);
            }
        }
        // 退出星球建设触发游戏立即刷新 BlockTerrainInfo/*_OpenArea.bin 与 Navmesh/*.nav
        if (!tap_ref(ui_.top_exit_btn, 2.00)) return false;

        const std::optional<WorldCell> expected_hint =
            expected_target_hint.has_value()
                ? expected_target_hint
                : (global_mode ? std::nullopt : std::optional<WorldCell>{anchor_cell});
        std::optional<WorldCell> true_probe_v;
        std::string lock_source = "none";
        bool file_updated = false;
        std::size_t last_after_n = 0u;
        for (int poll = 0; poll < 12 && !ctx_.should_stop(); ++poll) {
            const auto after_snap = read_live_open_area_snapshot(active_key);
            if (after_snap.has_value() && !after_snap->cells.empty()) {
                last_after_n = after_snap->cells.size();
                const bool changed = (after_snap->mtime_ticks != before_snap->mtime_ticks) ||
                                     (after_snap->file_size != before_snap->file_size) ||
                                     (after_snap->oa_fnv1a64 != before_snap->oa_fnv1a64) ||
                                     (after_snap->nav_mtime_ticks != before_snap->nav_mtime_ticks) ||
                                     (after_snap->nav_fnv1a64 != before_snap->nav_fnv1a64);
                if (changed) {
                    file_updated = true;
                    sleep_s(0.45);
                    const auto settled_snap = read_live_open_area_snapshot(active_key);
                    const auto& snap_use = (settled_snap.has_value() && !settled_snap->cells.empty())
                                               ? *settled_snap
                                               : *after_snap;
                    last_after_n = snap_use.cells.size();
                    true_probe_v = resolve_single_vertex_probe_from_open_area_diff(
                        before_oa, snap_use.cells, expected_hint);
                    if (!true_probe_v.has_value() && expected_hint.has_value()) {
                        // 若粗飞镜偏离预期 >14 格，兜底按全岛唯一 4x4 (area>=10，免疫 3x3 行走 NPC) 检索标定物！
                        true_probe_v = resolve_single_vertex_probe_from_open_area_diff(
                            before_oa, snap_use.cells, std::nullopt);
                    }
                    if (true_probe_v.has_value()) {
                        lock_source = "OpenArea_4x4";
                        break;
                    }
                    if (!before_snap->nvdb_heights.empty() && !snap_use.nvdb_heights.empty()) {
                        true_probe_v = resolve_landmark_vertex_from_nvdb_diff(
                            before_snap->nvdb_heights, snap_use.nvdb_heights, expected_hint);
                        if (!true_probe_v.has_value() && expected_hint.has_value()) {
                            true_probe_v = resolve_landmark_vertex_from_nvdb_diff(
                                before_snap->nvdb_heights, snap_use.nvdb_heights, std::nullopt);
                        }
                        if (true_probe_v.has_value()) {
                            lock_source = "NVDB_3D";
                            break;
                        }
                    }
                }
            }
            sleep_s(0.80);
        }

        // 立刻重进星球建设：若此前经左摇杆飞往目标区，先切回基线胶囊并按原路飞回标定物上方，
        // 视觉看到并匹配 pre_exit_ortho 亚像素锁定 0.02 格精确坐标，再把临时物理标定物降回原高程！
        if (!ensure_road_mode_ready(res)) return false;
        active_top_tab_ = PlanetTopTab::Road;
        active_material_id_.clear();
        current_material_page_ = 0;
        active_brush_size_ = 0;

        double relock_dx_cells = 0.0;
        double relock_dz_cells = 0.0;
        bool relock_matched = replay_hops.empty();
        if (!replay_hops.empty()) {
            int live_reenter_cap = reenter_from_capsule;
            if (auto f_re = capture_norm(); f_re.has_value()) {
                if (const auto obs_re = read_active_layer_capsule(f_re->view()); obs_re.has_value()) {
                    live_reenter_cap = *obs_re;
                }
            }
            if (live_reenter_cap != reenter_to_capsule) {
                (void)switch_layer_capsule(live_reenter_cap, reenter_to_capsule);
            }
            for (const auto& [ux, uy, hms] : replay_hops) {
                if (ctx_.should_stop()) break;
                (void)hold_pan_joystick(ux, uy, hms);
            }
            if (pre_exit_ortho.has_value()) {
                auto try_see_landmark = [&]() -> bool {
                    auto f_post = capture_norm();
                    if (!f_post.has_value()) return false;
                    const OrthoPatch post_ortho = warp_frame_to_ortho(f_post->view(), calib_);
                    const OrthoShiftResult om = correlate_ortho_patches(*pre_exit_ortho, post_ortho, 50, 40);
                    if (om.valid && om.r1 >= 0.50) {
                        relock_dx_cells = om.d_cam_gx;
                        relock_dz_cells = om.d_cam_gz;
                        relock_matched = true;
                        ctx_.emit_log("【蓝图实机建设】已视觉看到并锁定目标物理标定物：重进微偏=(" +
                                      std::to_string(relock_dx_cells).substr(0, 5) + "," +
                                      std::to_string(relock_dz_cells).substr(0, 5) + ")格 (r1=" +
                                      std::to_string(om.r1).substr(0, 5) + ")");
                        return true;
                    }
                    return false;
                };
                if (!try_see_landmark()) {
                    // 若跨岛长飞存在 >4 格开环余差，在周边做 4 向短距搜寻直至视觉看到标定物
                    const std::array<std::tuple<double, double, int>, 4> search_hops = {{
                        {1.0, 0.0, 700}, {-1.0, 0.0, 1200}, {0.5, -0.866, 900}, {0.0, 1.0, 1100}
                    }};
                    for (const auto& [sux, suy, shms] : search_hops) {
                        if (ctx_.should_stop()) break;
                        if (!hold_pan_joystick(sux, suy, shms)) break;
                        if (try_see_landmark()) break;
                    }
                }
            }
        }

        if (!true_probe_v.has_value()) {
            if (switch_planet_top_tab(PlanetTopTab::Terrain, res)) {
                (void)switch_brush_size(1, res);
                (void)tap_ref(ui_.tool_clear_btn, 0.28);
                const Point restore_pt{
                    static_cast<int>(std::lround(640.0 + (static_cast<double>(probe_pt.x) - 640.0) *
                                                         (1.0 + calib_.elevation_parallax_x_scale_per_level))),
                    static_cast<int>(std::lround(static_cast<double>(probe_pt.y) + calib_.elevation_parallax_y_px_per_level)),
                };
                (void)tap_ref(restore_pt, 0.35);
                (void)commit_in_game_save(res);
            }
            ctx_.emit_level_log(
                common::LogLevel::Warn,
                "【蓝图实机建设】实时地图缓存物理标定物未检出差集(file=" + before_snap->path_str +
                    " updated=" + std::to_string(file_updated ? 1 : 0) + " before=" +
                    std::to_string(before_oa.size()) + " after=" + std::to_string(last_after_n) +
                    " pt=(" + std::to_string(probe_pt.x) + "," + std::to_string(probe_pt.y) + "))");
            return false;
        }
        const auto rel_opt = calib_.screen_to_world_rel(static_cast<double>(probe_pt.x), static_cast<double>(probe_pt.y));
        if (!rel_opt.has_value()) return false;
        const double new_cam_gx = (static_cast<double>(true_probe_v->gx) - 0.5) - rel_opt->first + relock_dx_cells;
        const double new_cam_gz = (static_cast<double>(true_probe_v->gz) - 0.5) - rel_opt->second + relock_dz_cells;
        const int delta_gx = static_cast<int>(std::lround(new_cam_gx - calib_.cam_anchor_gx));
        const int delta_gz = static_cast<int>(std::lround(new_cam_gz - calib_.cam_anchor_gz));
        if (!global_mode && !expected_target_hint.has_value() && (std::abs(delta_gx) > 12 || std::abs(delta_gz) > 12)) {
            ctx_.emit_level_log(
                common::LogLevel::Warn,
                "【蓝图实机建设】中心探针纠偏量异常 (" + std::to_string(delta_gx) + "," +
                    std::to_string(delta_gz) + ")，已安全忽略以防错位");
            return false;
        }
        calib_.cam_anchor_gx = new_cam_gx;
        calib_.cam_anchor_gz = new_cam_gz;
        anchor_cell = WorldCell{
            static_cast<int>(std::lround(new_cam_gx)),
            static_cast<int>(std::lround(new_cam_gz)),
        };
        calib_.anchor_cell = anchor_cell;
        const Point a_pt = calib_.world_to_screen(calib_.anchor_cell);
        calib_.anchor_px_x = static_cast<double>(a_pt.x);
        calib_.anchor_px_y = static_cast<double>(a_pt.y);

        if (!relock_matched) {
            ctx_.emit_level_log(common::LogLevel::Warn,
                                "【蓝图实机建设】重进飞镜后未能视觉看到目标物理标定物，已安全拦截避免错位");
            return false;
        }
        // 若调用方要求保留标定物直至全部施工完成后再统一清除，则暂不清除并返回其精确世界顶点与正射指纹！
        if (out_deferred_landmark != nullptr) {
            *out_deferred_landmark = *true_probe_v;
            if (out_deferred_landmark_ortho != nullptr && pre_exit_ortho.has_value()) {
                *out_deferred_landmark_ortho = *pre_exit_ortho;
            }
            if (out_deferred_landmark_cam != nullptr) {
                *out_deferred_landmark_cam = {
                    (static_cast<double>(true_probe_v->gx) - 0.5) - rel_opt->first,
                    (static_cast<double>(true_probe_v->gz) - 0.5) - rel_opt->second,
                };
            }
        } else if (switch_planet_top_tab(PlanetTopTab::Terrain, res)) {
            (void)switch_brush_size(1, res);
            (void)tap_ref(ui_.tool_clear_btn, 0.28);
            if (!flight_hops.empty()) {
                (void)ensure_cell_in_safe_viewport(
                    *true_probe_v, 1, res, /*allow_ground_resnap=*/false, calib_.reference_build_level + 1,
                    /*is_vertex_grid=*/true, /*max_pan_iters=*/10);
            }
            const Point restore_pt = flight_hops.empty()
                ? Point{
                      static_cast<int>(std::lround(640.0 + (static_cast<double>(probe_pt.x) - 640.0) *
                                                           (1.0 + calib_.elevation_parallax_x_scale_per_level))),
                      static_cast<int>(std::lround(static_cast<double>(probe_pt.y) + calib_.elevation_parallax_y_px_per_level)),
                  }
                : calib_.world_vertex_to_screen_at_level(*true_probe_v, calib_.reference_build_level + 1);
            (void)tap_ref(restore_pt, 0.35);
            (void)commit_in_game_save(res);
        }
        res.center_cache_calibrated = true;
        res.center_probe_correction = WorldCell{delta_gx, delta_gz};
        res.arrived_world_cell = anchor_cell;
        ctx_.emit_log("【蓝图实机建设】实时地图缓存物理标定物锁位成功(" + lock_source + ")：标定物顶点=(" +
                      std::to_string(true_probe_v->gx) + "," + std::to_string(true_probe_v->gz) +
                      ")，当前镜头绝对坐标=(" + std::to_string(calib_.cam_anchor_gx).substr(0, 6) + "," +
                      std::to_string(calib_.cam_anchor_gz).substr(0, 6) + ")！");
        return true;
    }

    void execute_elevation_passes(const ElevationBuildPlan& elev_plan,
                                  bool lowering_only,
                                  WorldCell blueprint_center,
                                  std::size_t max_cells_this_session,
                                  std::vector<LiveJournalEntry>& journal,
                                  std::set<JournalKey>& verified_keys,
                                  bool& journal_dirty,
                                  const fs::path& journal_path,
                                  std::size_t& dirty_since_save,
                                  BlueprintLiveRunResult& res) {
        (void)blueprint_center;
        if (!switch_planet_top_tab(PlanetTopTab::Terrain, res)) {
            res.warnings.push_back("未能切入顶栏「山体」页签，跳过该段地形升降");
            return;
        }
        const Point active_tool_btn = lowering_only ? ui_.tool_clear_btn : ui_.tool_pave_btn;
        (void)tap_ref(active_tool_btn, 0.30);

        const double view_cx = static_cast<double>(ui_.safe_viewport.x) + ui_.safe_viewport.w * 0.5;
        const double view_cy = static_cast<double>(ui_.safe_viewport.y) + ui_.safe_viewport.h * 0.5;
        const std::size_t mid_save_stride =
            (max_cells_this_session > static_cast<std::size_t>(std::max(1, cfg_.batch_limit)))
                ? std::max<std::size_t>(static_cast<std::size_t>(std::max(1, cfg_.batch_limit)), 45u)
                : static_cast<std::size_t>(std::max(1, cfg_.batch_limit));

        for (const auto& pass : elev_plan.passes) {
            if (lowering_only ? (pass.step_delta >= 0) : (pass.step_delta <= 0)) continue;
            if (ctx_.should_stop()) break;

            ctx_.emit_log("【蓝图实机建设】开始「山体」" + std::string(lowering_only ? "下挖(-)" : "抬升(+)") +
                          " 趟次 #" + std::to_string(pass.pass_index) + " (" +
                          std::to_string(pass.from_level) + "层->" + std::to_string(pass.to_level) + "层，共 " +
                          std::to_string(pass.cell_count()) + " 格)…");

            struct PendingElevTask {
                const TerrainBrushStamp* st = nullptr;
                std::string jtid;
                int min_gx = 0;
                int max_gx = 0;
                int min_gz = 0;
                int max_gz = 0;
                bool done = false;
            };
            std::vector<PendingElevTask> tasks;
            tasks.reserve(pass.stamps.size());
            for (const auto& st : pass.stamps) {
                const std::string base_tid = st.source_target_ids.empty() ? "elev" : st.source_target_ids.front();
                const std::string jtid = "elev_p" + std::to_string(pass.pass_index) + ":" + base_tid;
                if (cells_already_verified(st.covered_cells, jtid, verified_keys)) {
                    res.skipped_journal_cells += st.covered_cells.size();
                    terrain_3d_modified_ = true;
                    continue;
                }
                int lo_x = st.center.gx, hi_x = st.center.gx;
                int lo_z = st.center.gz, hi_z = st.center.gz;
                for (const auto& wc : st.covered_cells) {
                    lo_x = std::min(lo_x, wc.gx);
                    hi_x = std::max(hi_x, wc.gx);
                    lo_z = std::min(lo_z, wc.gz);
                    hi_z = std::max(hi_z, wc.gz);
                }
                tasks.push_back(PendingElevTask{&st, jtid, lo_x, hi_x, lo_z, hi_z, false});
            }

            // Painter's Order 3D 遮挡前置依赖（严格偏序，绝不对同带并排 3x3 互相死锁！）：
            // - 抬升 (+) 绝不可先抬南格再抬北格（3 层前景块向北投影 -43px 会拦截射线叠成高塔）。
            // - 从高台拆除 (>参考层) 才需要南->北约束；平地下挖 (2层->1层) 向下沉降永不遮挡北格，免阻塞防跨坑往返！
            auto is_blocked_by_painter_order = [&](std::size_t idx) -> bool {
                if (lowering_only && pass.from_level <= calib_.reference_build_level) {
                    return false;
                }
                const auto& cur = tasks[idx];
                for (std::size_t j = 0; j < tasks.size(); ++j) {
                    if (j == idx || tasks[j].done) continue;
                    const auto& other = tasks[j];
                    const bool horiz_overlap =
                        (other.max_gx >= cur.min_gx - 1) && (other.min_gx <= cur.max_gx + 1);
                    if (!horiz_overlap) continue;
                    if (!lowering_only) {
                        if (other.min_gz > cur.min_gz || (other.min_gz == cur.min_gz && other.max_gz > cur.max_gz)) {
                            return true;
                        }
                    } else {
                        if (other.max_gz < cur.max_gz || (other.max_gz == cur.max_gz && other.min_gz < cur.min_gz)) {
                            return true;
                        }
                    }
                }
                return false;
            };

            while (!ctx_.should_stop() &&
                   (res.elevation_steps_applied + res.water_cells_applied + res.verified_cells) < max_cells_this_session) {
                std::size_t best_i = tasks.size();
                int best_row_key = std::numeric_limits<int>::max();
                int best_tier = 99;
                double best_dist = 1e18;
                for (std::size_t i = 0; i < tasks.size(); ++i) {
                    if (tasks[i].done) continue;
                    if (is_blocked_by_painter_order(i)) continue;
                    const int b = (tasks[i].st->brush_size == 3) ? 3 : 1;
                    const WorldCell tv =
                        (b == 3) ? WorldCell{tasks[i].st->center.gx + 1, tasks[i].st->center.gz + 1} : tasks[i].st->center;
                    const Rect sr = calib_.safe_rect_for_brush(ui_.safe_viewport, b, (b == 3) ? 4 : 16);
                    const Point pt = calib_.world_vertex_to_screen_at_level(tv, pass.from_level);
                    const bool in_v = rect_contains(sr, pt);
                    const bool same_brush = (active_brush_size_ == b);
                    int row_key = 0;
                    double order_key = 0.0;
                    if (lowering_only) {
                        // 下挖阶段按 3 行条带由南往北蛇形推进（偶数带自西向东、奇数带自东向西），
                        // 彻底消除跨坑对角折返（15x15 池底从 94 移镜直降至 ~20 次短移镜，零 3D 尺度累积漂移！）
                        const int band_idx = ((tasks[i].min_gz >= 0) ? tasks[i].min_gz : -tasks[i].min_gz) / 3;
                        row_key = band_idx;
                        const bool rev_x = (band_idx % 2) != 0;
                        order_key = rev_x ? -static_cast<double>(tasks[i].st->center.gx)
                                          : +static_cast<double>(tasks[i].st->center.gx);
                    } else {
                        // 抬升阶段严格按 3 行带从北往南 Painter's Order 蛇形扫描（偶数带自西向东、奇数带自东向西）！
                        row_key = -tasks[i].max_gz;
                        const int band_idx = ((tasks[i].max_gz >= 0) ? tasks[i].max_gz : -tasks[i].max_gz) / 3;
                        const bool rev_x = (band_idx % 2) != 0;
                        order_key = rev_x ? -static_cast<double>(tasks[i].st->center.gx)
                                          : +static_cast<double>(tasks[i].st->center.gx);
                    }
                    const int tier = in_v ? (same_brush ? 0 : 1) : 2;
                    const double d = in_v ? std::hypot(static_cast<double>(pt.x) - view_cx,
                                                       static_cast<double>(pt.y) - view_cy)
                                          : order_key;
                    if (row_key < best_row_key ||
                        (row_key == best_row_key && (tier < best_tier || (tier == best_tier && d < best_dist)))) {
                        best_row_key = row_key;
                        best_tier = tier;
                        best_dist = d;
                        best_i = i;
                    }
                }
                if (best_i >= tasks.size()) {
                    // 安全兜底（理论上 DAG 必有源点，不会触发）：退回任意未完成节点防死循环
                    for (std::size_t i = 0; i < tasks.size(); ++i) {
                        if (!tasks[i].done) {
                            best_i = i;
                            break;
                        }
                    }
                }
                if (best_i >= tasks.size()) break;

                auto& tk = tasks[best_i];
                tk.done = true;
                const auto& st = *tk.st;
                const int brush = (st.brush_size == 3) ? 3 : 1;
                // MuMu 实机与 UBLK 逐顶点 X 光双实锤：Tab #3「山体」3 格笔刷以点击点为东北角展开 [-2..0]x[-2..0]
                // （相对 1 格笔刷中心偏移 (-1, -1)），故欲覆盖 [cx-1..cx+1]x[cz-1..cz+1] 须点击东北角顶点 (cx+1, cz+1)。
                const WorldCell tap_vertex =
                    (brush == 3) ? WorldCell{st.center.gx + 1, st.center.gz + 1} : st.center;
                if (active_brush_size_ != brush) {
                    if (!switch_brush_size(brush, res)) {
                        record_cells_state(st.covered_cells, tk.jtid, "terrain", "BLOCKED", journal, verified_keys, journal_dirty);
                        res.blocked_cells += st.covered_cells.size();
                        continue;
                    }
                }
                if (!ensure_cell_in_safe_viewport(
                        tap_vertex, brush, res, /*allow_ground_resnap=*/false, pass.from_level, /*is_vertex_grid=*/true)) {
                    record_cells_state(st.covered_cells, tk.jtid, "terrain", "BLOCKED", journal, verified_keys, journal_dirty);
                    res.blocked_cells += st.covered_cells.size();
                    continue;
                }
                const Point pt = calib_.world_vertex_to_screen_at_level(tap_vertex, pass.from_level);
                if (execute_single_terrain_or_water_tap(
                        pt, brush, st.center, pass.to_level, active_tool_btn, /*is_elevation_tab=*/true, res)) {
                    record_cells_state(st.covered_cells, tk.jtid, "terrain", "VERIFIED", journal, verified_keys, journal_dirty);
                    res.elevation_steps_applied += st.covered_cells.size();
                    dirty_since_save += st.covered_cells.size();
                } else {
                    record_cells_state(st.covered_cells, tk.jtid, "terrain", "BLOCKED", journal, verified_keys, journal_dirty);
                    res.blocked_cells += st.covered_cells.size();
                }

                if (dirty_since_save >= mid_save_stride) {
                    if (commit_in_game_save(res)) dirty_since_save = 0u;
                    if (journal_dirty) {
                        (void)save_live_execution_journal_atomic(journal_path, journal);
                        journal_dirty = false;
                    }
                }
            }
        }
        if (dirty_since_save > 0u) {
            if (commit_in_game_save(res)) dirty_since_save = 0u;
        }
        if (journal_dirty) {
            (void)save_live_execution_journal_atomic(journal_path, journal);
            journal_dirty = false;
        }
    }

    void execute_water_plan(const WaterBuildPlan& water_plan,
                            bool elevated_only,
                            std::size_t max_cells_this_session,
                            std::vector<LiveJournalEntry>& journal,
                            std::set<JournalKey>& verified_keys,
                            bool& journal_dirty,
                            const fs::path& journal_path,
                            std::size_t& dirty_since_save,
                            BlueprintLiveRunResult& res) {
        if (!switch_planet_top_tab(PlanetTopTab::Water, res)) {
            res.warnings.push_back("未能切入顶栏「河流」页签，跳过水域施工");
            return;
        }
        std::size_t subset_dig = 0u;
        std::size_t subset_fill = 0u;
        for (const auto& run : water_plan.runs) {
            const bool is_elev = (run.build_level > calib_.reference_build_level);
            if (is_elev != elevated_only) continue;
            if (run.water_present) subset_dig += run.cell_count();
            else subset_fill += run.cell_count();
        }
        ctx_.emit_log("【蓝图实机建设】开始「河流」" +
                      std::string(elevated_only ? "高层瀑布水域" : "低/平层护城河") + "挖填施工：挖河 " +
                      std::to_string(subset_dig) + " 格｜填平 " + std::to_string(subset_fill) + " 格…");

        const double view_cx = static_cast<double>(ui_.safe_viewport.x) + ui_.safe_viewport.w * 0.5;
        const double view_cy = static_cast<double>(ui_.safe_viewport.y) + ui_.safe_viewport.h * 0.5;
        const std::size_t mid_save_stride =
            (max_cells_this_session > static_cast<std::size_t>(std::max(1, cfg_.batch_limit)))
                ? std::max<std::size_t>(static_cast<std::size_t>(std::max(1, cfg_.batch_limit)), 45u)
                : static_cast<std::size_t>(std::max(1, cfg_.batch_limit));

        for (const bool want_dig : {false, true}) {
            struct PendingWaterTask {
                const WaterBrushStamp* st = nullptr;
                std::string jtid;
                bool done = false;
            };
            std::vector<PendingWaterTask> tasks;
            for (const auto& run : water_plan.runs) {
                const bool is_elev = (run.build_level > calib_.reference_build_level);
                if (is_elev != elevated_only || run.water_present != want_dig) continue;
                for (const auto& st : run.stamps) {
                    const std::string base_tid = st.source_target_ids.empty() ? "water" : st.source_target_ids.front();
                    const std::string jtid = std::string(want_dig ? "water_dig:" : "water_fill:") + base_tid;
                    if (cells_already_verified(st.covered_cells, jtid, verified_keys)) {
                        res.skipped_journal_cells += st.covered_cells.size();
                        continue;
                    }
                    tasks.push_back(PendingWaterTask{&st, jtid, false});
                }
            }
            if (tasks.empty() || ctx_.should_stop()) continue;

            const Point active_tool_btn = want_dig ? ui_.tool_pave_btn : ui_.tool_clear_btn;
            (void)tap_ref(active_tool_btn, 0.30);

            while (!ctx_.should_stop() &&
                   (res.elevation_steps_applied + res.water_cells_applied + res.verified_cells) < max_cells_this_session) {
                std::size_t best_i = tasks.size();
                int best_lvl = std::numeric_limits<int>::max();
                int best_band = std::numeric_limits<int>::max();
                int best_tier = 99;
                double best_dist = 1e18;
                for (std::size_t i = 0; i < tasks.size(); ++i) {
                    if (tasks[i].done) continue;
                    const int b = (tasks[i].st->brush_size == 3) ? 3 : 1;
                    const WorldCell tv =
                        (b == 3) ? WorldCell{tasks[i].st->center.gx + 1, tasks[i].st->center.gz + 1} : tasks[i].st->center;
                    const Rect sr = calib_.safe_rect_for_brush(ui_.safe_viewport, b, (b == 3) ? 4 : 16);
                    const Point pt = calib_.world_vertex_to_screen_at_level(tv, tasks[i].st->build_level);
                    const bool in_v = rect_contains(sr, pt);
                    const bool same_brush = (active_brush_size_ == b);
                    // 高层瀑布严格按高程递增（先 3 层再 4 层顶瀑布）+ 3 行条带由北往南蛇形推进，杜绝顶瀑布悬空与四面八方乱跳！
                    const int lvl = tasks[i].st->build_level;
                    const int band = -(tasks[i].st->center.gz / 3);
                    const bool rev_x = (std::abs(band) % 2) != 0;
                    const int tier = in_v ? (same_brush ? 0 : 1) : 2;
                    const double d = in_v
                        ? std::hypot(static_cast<double>(pt.x) - view_cx, static_cast<double>(pt.y) - view_cy)
                        : (rev_x ? -static_cast<double>(tasks[i].st->center.gx)
                                 : +static_cast<double>(tasks[i].st->center.gx));
                    if (lvl < best_lvl ||
                        (lvl == best_lvl &&
                         (band < best_band ||
                          (band == best_band && (tier < best_tier || (tier == best_tier && d < best_dist)))))) {
                        best_lvl = lvl;
                        best_band = band;
                        best_tier = tier;
                        best_dist = d;
                        best_i = i;
                    }
                }
                if (best_i >= tasks.size()) break;

                auto& tk = tasks[best_i];
                tk.done = true;
                const auto& st = *tk.st;
                const int brush = (st.brush_size == 3) ? 3 : 1;
                // MuMu 实机实锤：Tab #4「河流」3 格笔刷与山体一致，以点击点为东北角展开 [-2..0]x[-2..0]（dx=-53px, dy=+57.5px），
                // 欲覆盖 [cx-1..cx+1]x[cz-1..cz+1] 须点击东北角顶点 (cx+1, cz+1)。
                const WorldCell tap_vertex =
                    (brush == 3) ? WorldCell{st.center.gx + 1, st.center.gz + 1} : st.center;
                if (active_brush_size_ != brush) {
                    if (!switch_brush_size(brush, res)) {
                        record_cells_state(st.covered_cells, tk.jtid, "water", "BLOCKED", journal, verified_keys, journal_dirty);
                        res.blocked_cells += st.covered_cells.size();
                        continue;
                    }
                }
                if (!ensure_cell_in_safe_viewport(
                        tap_vertex, brush, res, /*allow_ground_resnap=*/false, st.build_level, /*is_vertex_grid=*/true)) {
                    record_cells_state(st.covered_cells, tk.jtid, "water", "BLOCKED", journal, verified_keys, journal_dirty);
                    res.blocked_cells += st.covered_cells.size();
                    continue;
                }
                const Point pt = calib_.world_vertex_to_screen_at_level(tap_vertex, st.build_level);
                if (execute_single_terrain_or_water_tap(
                        pt, brush, st.center, st.build_level, active_tool_btn, /*is_elevation_tab=*/false, res)) {
                    record_cells_state(st.covered_cells, tk.jtid, "water", "VERIFIED", journal, verified_keys, journal_dirty);
                    res.water_cells_applied += st.covered_cells.size();
                    dirty_since_save += st.covered_cells.size();
                } else {
                    record_cells_state(st.covered_cells, tk.jtid, "water", "BLOCKED", journal, verified_keys, journal_dirty);
                    res.blocked_cells += st.covered_cells.size();
                }

                if (dirty_since_save >= mid_save_stride) {
                    if (commit_in_game_save(res)) dirty_since_save = 0u;
                    if (journal_dirty) {
                        (void)save_live_execution_journal_atomic(journal_path, journal);
                        journal_dirty = false;
                    }
                }
            }
        }
        if (dirty_since_save > 0u) {
            if (commit_in_game_save(res)) dirty_since_save = 0u;
        }
        if (journal_dirty) {
            (void)save_live_execution_journal_atomic(journal_path, journal);
            journal_dirty = false;
        }
    }

    void execute_road_runs_subset(const RoadBuildPlan& plan,
                                  bool lowered_only,
                                  bool has_terrain_shaping,
                                  WorldCell blueprint_center,
                                  std::size_t max_cells_this_session,
                                  std::vector<LiveJournalEntry>& journal,
                                  std::set<JournalKey>& verified_keys,
                                  bool& journal_dirty,
                                  const fs::path& journal_path,
                                  std::size_t& dirty_since_save,
                                  BlueprintLiveRunResult& res) {
        if (!switch_planet_top_tab(PlanetTopTab::Road, res)) {
            res.warnings.push_back("未能切回顶栏「路面」页签，跳过该段路面铺装");
            return;
        }

        struct PendingStampTask {
            const RoadBuildRun* run = nullptr;
            std::size_t stamp_idx = 0u;
            bool done = false;
        };
        std::map<std::string, std::vector<PendingStampTask>> tasks_by_mat;
        std::vector<std::string> mat_order;
        std::map<std::string, std::size_t> in_view_cells;
        const Rect init_safe_1 = calib_.safe_rect_for_brush(ui_.safe_viewport, 1, 16);
        const Rect init_safe_3 = calib_.safe_rect_for_brush(ui_.safe_viewport, 3, 4);
        for (const auto& r_item : plan.runs) {
            const bool is_lower = has_terrain_shaping && r_item.material_id != "__CLEAR__" &&
                                  (r_item.build_level <= calib_.reference_build_level);
            if (lowered_only != is_lower) continue;
            if (tasks_by_mat.find(r_item.material_id) == tasks_by_mat.end()) {
                mat_order.push_back(r_item.material_id);
            }
            const Rect& sr = (r_item.brush_size == 3) ? init_safe_3 : init_safe_1;
            for (std::size_t si = 0; si < r_item.stamps.size(); ++si) {
                tasks_by_mat[r_item.material_id].push_back(PendingStampTask{&r_item, si, false});
                if (rect_contains(sr, calib_.world_to_screen_at_level(r_item.stamps[si].center, r_item.build_level))) {
                    in_view_cells[r_item.material_id] += r_item.stamps[si].covered_cells.size();
                }
            }
        }
        if (mat_order.empty()) return;
        std::size_t subset_total_cells = 0u;
        for (const auto& kv : tasks_by_mat) {
            for (const auto& tk : kv.second) {
                subset_total_cells += tk.run->stamps[tk.stamp_idx].covered_cells.size();
            }
        }
        ctx_.emit_log("【蓝图实机建设】开始「路面」" +
                      std::string(lowered_only ? "凹坑低层" : "平/高层") + "铺装（" +
                      std::to_string(mat_order.size()) + " 种材质，共 " +
                      std::to_string(subset_total_cells) + " 格）…");
        std::stable_sort(mat_order.begin(), mat_order.end(), [&](const std::string& a, const std::string& b) {
            return in_view_cells[a] > in_view_cells[b];
        });

        auto stamp_already_verified = [&](const RoadBrushStamp& st) {
            const std::string tid = st.source_target_ids.empty() ? "road" : st.source_target_ids.front();
            for (const auto& wc : st.covered_cells) {
                if (verified_keys.count(JournalKey{b0_.blueprint_id, b0_.revision, tid, wc.gx, wc.gz}) == 0u) {
                    return false;
                }
            }
            return !st.covered_cells.empty();
        };

        const double view_cx = static_cast<double>(ui_.safe_viewport.x) + ui_.safe_viewport.w * 0.5;
        const double view_cy = static_cast<double>(ui_.safe_viewport.y) + ui_.safe_viewport.h * 0.5;
        const std::size_t mid_save_stride =
            (max_cells_this_session > static_cast<std::size_t>(std::max(1, cfg_.batch_limit)))
                ? std::max<std::size_t>(static_cast<std::size_t>(std::max(1, cfg_.batch_limit)), 45u)
                : static_cast<std::size_t>(std::max(1, cfg_.batch_limit));

        for (const std::string& mat_id : mat_order) {
            if (ctx_.should_stop()) {
                res.stop_code = "stopped";
                res.message = "收到停止指令，已保存当前已完成批次";
                break;
            }
            if ((res.elevation_steps_applied + res.water_cells_applied + res.verified_cells) >= max_cells_this_session) {
                res.warnings.push_back("已达到本批核验上限（" + std::to_string(max_cells_this_session) + " 格），暂停待下一轮核验");
                break;
            }

            auto& tasks = tasks_by_mat[mat_id];
            std::size_t mat_pending_cells = 0u;
            for (auto& tk : tasks) {
                const auto& st = tk.run->stamps[tk.stamp_idx];
                if (stamp_already_verified(st)) {
                    res.skipped_journal_cells += st.covered_cells.size();
                    tk.done = true;
                } else {
                    mat_pending_cells += st.covered_cells.size();
                }
            }
            if (mat_pending_cells == 0u) continue;

            const bool is_clear_mode = (mat_id == "__CLEAR__");
            if (is_clear_mode) {
                (void)tap_ref(ui_.tool_clear_btn, 0.28);
                active_material_id_.clear();
            } else {
                const auto slot_it = slot_cache_.find(mat_id);
                if (slot_it == slot_cache_.end()) {
                    res.missing_material_cells += mat_pending_cells;
                    if (std::find(res.missing_materials.begin(), res.missing_materials.end(), mat_id) ==
                        res.missing_materials.end()) {
                        res.missing_materials.push_back(mat_id);
                    }
                    continue;
                }

                if (active_material_id_ != mat_id) {
                    if (!select_material(slot_it->second, res)) {
                        res.warnings.push_back("切换材质失败，跳过该材质: " + mat_id);
                        res.blocked_cells += mat_pending_cells;
                        continue;
                    }
                }
            }

            while (!ctx_.should_stop() &&
                   (res.elevation_steps_applied + res.water_cells_applied + res.verified_cells) < max_cells_this_session) {
                std::size_t best_i = tasks.size();
                int best_group = std::numeric_limits<int>::max();
                int best_tier = 99;
                double best_dist = 1e18;
                for (std::size_t i = 0; i < tasks.size(); ++i) {
                    if (tasks[i].done) continue;
                    const int b = (tasks[i].run->brush_size == 3) ? 3 : 1;
                    const Rect sr = calib_.safe_rect_for_brush(ui_.safe_viewport, b, (b == 3) ? 4 : 16);
                    const WorldCell st_c = tasks[i].run->stamps[tasks[i].stamp_idx].center;
                    const Point pt = calib_.world_to_screen_at_level(st_c, tasks[i].run->build_level);
                    const bool in_v = rect_contains(sr, pt);
                    const bool same_brush = (active_brush_size_ == b);
                    // 低层池底按 3 行条带蛇形连续铺装；高层围堰按顺时针方位角（北->东->南->西）连续铺装，零跨图乱跳！
                    const int band_idx = (st_c.gz >= 0 ? st_c.gz : -st_c.gz) / 3;
                    const int group = lowered_only ? band_idx : 0;
                    const int tier = in_v ? (same_brush ? 0 : 1) : 2;
                    double d = std::hypot(static_cast<double>(pt.x) - view_cx, static_cast<double>(pt.y) - view_cy);
                    if (!in_v && lowered_only) {
                        const bool rev_x = (band_idx % 2) != 0;
                        d = rev_x ? -static_cast<double>(st_c.gx) : +static_cast<double>(st_c.gx);
                    } else if (!in_v && !lowered_only && has_terrain_shaping) {
                        // 顺时针极角：正北 (0, +1) -> 0，正东 (+1, 0) -> pi/2，正南 -> pi，正西 -> 3pi/2
                        double ang = std::atan2(static_cast<double>(st_c.gx - blueprint_center.gx),
                                                static_cast<double>(st_c.gz - blueprint_center.gz));
                        if (ang < 0.0) ang += 6.283185307179586;
                        d = ang;
                    }
                    if (group < best_group ||
                        (group == best_group && (tier < best_tier || (tier == best_tier && d < best_dist)))) {
                        best_group = group;
                        best_tier = tier;
                        best_dist = d;
                        best_i = i;
                    }
                }
                if (best_i >= tasks.size()) break;

                auto& tk = tasks[best_i];
                tk.done = true;
                const auto& st = tk.run->stamps[tk.stamp_idx];
                const int brush = (tk.run->brush_size == 3) ? 3 : 1;
                const int lvl = tk.run->build_level;

                if (active_brush_size_ != brush) {
                    if (!switch_brush_size(brush, res)) {
                        res.warnings.push_back("切换笔刷 " + std::to_string(brush) + " 格失败，跳过落点");
                        record_stamp_state(st, "BLOCKED", journal, verified_keys, journal_dirty);
                        res.blocked_cells += st.covered_cells.size();
                        continue;
                    }
                }

                if (!ensure_cell_in_safe_viewport(st.center, brush, res, /*allow_ground_resnap=*/!is_clear_mode, lvl)) {
                    record_stamp_state(st, "BLOCKED", journal, verified_keys, journal_dirty);
                    res.blocked_cells += st.covered_cells.size();
                    continue;
                }

                const Point pt = calib_.world_to_screen_at_level(st.center, lvl);
                bool built = false;
                if (is_clear_mode) {
                    if (tap_ref(pt, 0.28)) {
                        res.zero_touch_guaranteed = false;
                        (void)capture_without_active_cursor(ui_.tool_clear_btn);
                        built = true;
                    }
                } else {
                    built = execute_single_stamp(pt, brush, st.center, res, lvl);
                }
                if (built) {
                    record_stamp_state(st, "VERIFIED", journal, verified_keys, journal_dirty);
                    res.verified_cells += st.covered_cells.size();
                    dirty_since_save += st.covered_cells.size();
                } else {
                    record_stamp_state(st, "BLOCKED", journal, verified_keys, journal_dirty);
                    res.blocked_cells += st.covered_cells.size();
                }

                if (dirty_since_save >= mid_save_stride) {
                    if (commit_in_game_save(res)) dirty_since_save = 0u;
                    if (journal_dirty) {
                        (void)save_live_execution_journal_atomic(journal_path, journal);
                        journal_dirty = false;
                    }
                }
            }
            if (is_clear_mode && !ctx_.should_stop()) {
                (void)tap_ref(ui_.tool_pave_btn, 0.25);
            }
        }
        if (lowered_only && dirty_since_save > 0u) {
            if (commit_in_game_save(res)) dirty_since_save = 0u;
        }
        if (lowered_only && journal_dirty) {
            (void)save_live_execution_journal_atomic(journal_path, journal);
            journal_dirty = false;
        }
    }

    // 「印花 -> 绿茵场」实机已证实为单击即刻落印（并在落印格同步显示绿框），绝不可二次点击或点击任何空地停泊点！
    // 按视口内优先 + 最近邻调度执行全部白线格（将印花阶段移镜次数压至最低），并顺手借落印绿框实现零额外触控亚像素格相闭环。
    void execute_white_line_stamp_runs(const std::vector<const RoadBuildRun*>& stamp_runs,
                                       const std::set<std::pair<int, int>>& blocked_world_cells,
                                       BlueprintLiveRunResult& res,
                                       std::size_t& dirty_since_save) {
        if (stamp_runs.empty() || ctx_.should_stop()) return;
        struct PendingWhiteStamp {
            WorldCell center{};
            int build_level = 2;
            WhiteLineStampSlotMapping mapping{};
            bool done = false;
        };
        std::vector<PendingWhiteStamp> items;
        for (const RoadBuildRun* run : stamp_runs) {
            const auto mapping = resolve_white_line_stamp_slot(run->stamp_id);
            if (!mapping.has_value()) {
                res.warnings.push_back("未识别的白线印花类型，跳过: " + run->stamp_id);
                continue;
            }
            for (const auto& st : run->stamps) {
                if (blocked_world_cells.count({st.center.gx, st.center.gz}) > 0u) {
                    continue; // 底砖阻挡未铺的格绝不悬空印白线！
                }
                items.push_back(PendingWhiteStamp{st.center, run->build_level, *mapping, false});
            }
        }
        if (items.empty()) return;

        // Shift-Left 防错：切入「印花」前必须先将笔刷切回 1 格，杜绝游戏沿用 3 格笔刷在拐角落点一次印出 3x3 九宫格印花！
        if (active_brush_size_ != 1) {
            if (!switch_brush_size(1, res)) {
                res.warnings.push_back("印花前切回 1 格笔刷失败，已跳过白线覆印以防 3x3 九宫格错印");
                return;
            }
        }

        ctx_.emit_log("【蓝图实机建设】开始切换「印花 -> 绿茵场」单击覆印 " +
                      std::to_string(items.size()) + " 格有向白线印花…");
        if (!tap_ref(ui_.subtab_stamp_btn, 0.50)) return;
        if (!tap_ref(ui_.stamp_greenfield_card_btn, 0.90)) {
            (void)tap_ref(ui_.subtab_road_btn, 0.35);
            return;
        }
        int active_slot = -1;
        int active_rot = 0;

        const double view_cx = static_cast<double>(ui_.safe_viewport.x) + ui_.safe_viewport.w * 0.5;
        const double view_cy = static_cast<double>(ui_.safe_viewport.y) + ui_.safe_viewport.h * 0.5;

        while (!ctx_.should_stop()) {
            const Rect safe = calib_.safe_rect_for_brush(ui_.safe_viewport, 1, 16);
            std::size_t best_i = items.size();
            int best_tier = 99;
            double best_dist = 1e18;
            for (std::size_t i = 0; i < items.size(); ++i) {
                if (items[i].done) continue;
                const Point pt = calib_.world_to_screen_at_level(items[i].center, items[i].build_level);
                const bool in_v = rect_contains(safe, pt);
                const bool same_sr = (items[i].mapping.slot_index == active_slot &&
                                      items[i].mapping.rotations == active_rot);
                const bool same_slot = (items[i].mapping.slot_index == active_slot);
                // 视口内严格优先同槽同角 > 同槽 > 换槽；视口外直接奔向空间最近未印白线格，绝不跨过整个池塘追同方向线！
                const int tier = in_v ? (same_sr ? 0 : (same_slot ? 1 : 2)) : 4;
                const double d = std::hypot(static_cast<double>(pt.x) - view_cx,
                                            static_cast<double>(pt.y) - view_cy);
                if (tier < best_tier || (tier == best_tier && d < best_dist)) {
                    best_tier = tier;
                    best_dist = d;
                    best_i = i;
                }
            }
            if (best_i >= items.size()) break;

            auto& item = items[best_i];
            item.done = true;

            if (active_slot != item.mapping.slot_index) {
                const Point slot_pt{
                    static_cast<int>(std::lround(ui_.stamp_slot_first_x + item.mapping.slot_index * ui_.stamp_slot_step_x)),
                    ui_.stamp_slot_y,
                };
                if (!tap_ref(slot_pt, 0.32)) break;
                active_slot = item.mapping.slot_index;
                active_rot = 0; // MuMu 实测切换槽位自动重置旋转角为 0°
            }
            const int delta_rot = (item.mapping.rotations - active_rot + 4) % 4;
            for (int r = 0; r < delta_rot && !ctx_.should_stop(); ++r) {
                (void)tap_ref(ui_.stamp_rotate_btn, 0.28); // MuMu 实测顺时针 90°
            }
            active_rot = item.mapping.rotations;

            // 印花模式下禁止地面回锚点击（allow_ground_resnap=false），防止在空地误印白线！
            if (!ensure_cell_in_safe_viewport(item.center, 1, res, /*allow_ground_resnap=*/false, item.build_level)) continue;
            const Point pt = calib_.world_to_screen_at_level(item.center, item.build_level);
            if (!tap_ref(pt, 0.28)) break;
            res.zero_touch_guaranteed = false;

            // 校验本次落印是否产生绿框回执；若偶发丢点则立刻补点 1 次（杜绝白线断口），并借绿框实现零额外触控亚像素回锚
            auto after = capture_norm();
            PreviewProbeResult box{};
            if (after.has_value()) {
                box = probe_road_preview_box(
                    after->view(), pt,
                    static_cast<int>(std::lround(calib_.cell_w_px * 0.85)),
                    static_cast<int>(std::lround(calib_.cell_h_px * 0.85)));
            }
            if (!box.found && !box.blocked && !ctx_.should_stop()) {
                if (tap_ref(pt, 0.30)) {
                    after = capture_norm();
                    if (after.has_value()) {
                        box = probe_road_preview_box(
                            after->view(), pt,
                            static_cast<int>(std::lround(calib_.cell_w_px * 0.85)),
                            static_cast<int>(std::lround(calib_.cell_h_px * 0.85)));
                    }
                }
            }
            const int min_st_resnap_px = (item.build_level == calib_.reference_build_level) ? 380 : 650;
            if (box.found && !box.blocked && box.green_pixels >= min_st_resnap_px) {
                if (calib_.has_homography) {
                    if (const auto obs_rel = calib_.screen_to_world_rel_at_level(box.center.x, box.center.y, item.build_level);
                        obs_rel.has_value()) {
                        const double exp_rel_gx = static_cast<double>(item.center.gx) - calib_.cam_anchor_gx;
                        const double exp_rel_gz = static_cast<double>(item.center.gz) - calib_.cam_anchor_gz;
                        const double err_gx = obs_rel->first - exp_rel_gx;
                        const double err_gz = obs_rel->second - exp_rel_gz;
                        const double max_snap = (item.build_level == calib_.reference_build_level) ? 0.30 : 0.26;
                        if (std::abs(err_gx) <= max_snap && std::abs(err_gz) <= max_snap) {
                            calib_.cam_anchor_gx -= err_gx;
                            calib_.cam_anchor_gz -= err_gz;
                            const Point a_pt = calib_.world_to_screen(calib_.anchor_cell);
                            calib_.anchor_px_x = static_cast<double>(a_pt.x);
                            calib_.anchor_px_y = static_cast<double>(a_pt.y);
                            ++res.grid_phase_resnaps;
                        }
                    }
                } else {
                    const double rx = static_cast<double>(box.center.x - pt.x);
                    const double ry = static_cast<double>(box.center.y - pt.y);
                    if (std::abs(rx) <= 0.30 * calib_.cell_w_px && std::abs(ry) <= 0.30 * calib_.cell_h_px) {
                        calib_.anchor_px_x += rx;
                        calib_.anchor_px_y += ry;
                        ++res.grid_phase_resnaps;
                    }
                }
            }
            if (after.has_value() && mosaic_.ready() && !terrain_3d_modified_) {
                mosaic_.stamp(warp_frame_to_ortho(after->view(), calib_),
                              calib_.cam_anchor_gx, calib_.cam_anchor_gz, item.center, 0.85);
            }
            ++res.stamped_cells;
            ++dirty_since_save;
        }
        // MuMu 实测退回「路面」须先点合集返回圆钮 (62, 580)，再切回「路面」子页签 (67, 454)
        (void)tap_ref(ui_.stamp_back_btn, 0.38);
        (void)tap_ref(ui_.subtab_road_btn, 0.38);
    }

    bool commit_in_game_save(BlueprintLiveRunResult& res) {
        auto frame = capture_norm();
        if (!frame) return false;
        if (!is_right_action_button_lit(frame->view(), ui_.save_btn, ui_.right_btn_radius)) {
            return false;
        }
        if (!tap_ref(ui_.save_btn, 0.50)) return false;
        // 等待游戏内居中「保存成功」横幅彻底淡出且保存瞬时输入锁完全释放（实测含偶发 2.6~2.9s 存档锁），
        // 避免静止横幅劫持下一帧正射互相关峰值到 (0,0) 或吞掉紧随其后的摇杆移镜。
        sleep_s(2.50);
        ++res.save_commits;
        res.saved_in_game = true;
        return true;
    }

    void record_stamp_state(const RoadBrushStamp& st,
                            std::string_view state,
                            std::vector<LiveJournalEntry>& journal,
                            std::set<JournalKey>& verified_keys,
                            bool& journal_dirty) {
        const std::string tid = st.source_target_ids.empty() ? "road" : st.source_target_ids.front();
        const std::int64_t ts = now_epoch_ms();
        for (const auto& wc : st.covered_cells) {
            LiveJournalEntry entry{};
            entry.blueprint_id = b0_.blueprint_id;
            entry.revision = b0_.revision;
            entry.target_id = tid;
            entry.gx = wc.gx;
            entry.gz = wc.gz;
            entry.state = std::string(state);
            entry.material_id = st.material_id;
            entry.updated_at_ms = ts;
            const JournalKey key = make_journal_key(entry);
            bool replaced = false;
            for (auto& existing : journal) {
                if (make_journal_key(existing) == key) {
                    existing = entry;
                    replaced = true;
                    break;
                }
            }
            if (!replaced) {
                journal.push_back(std::move(entry));
            }
            if (state == "VERIFIED") {
                verified_keys.insert(key);
            }
            journal_dirty = true;
        }
    }

    TaskContext& ctx_;
    const BlueprintBuildConfig& cfg_;
    const BlueprintBuildResult& b0_;
    MobileRoadUiSpec ui_{};
    std::vector<RoadMaterialEntry> catalog_;
    std::map<std::string, DiscoveredMaterialSlot> slot_cache_;
    RoadViewportCalibration calib_{};
    std::string active_material_id_;
    PlanetTopTab active_top_tab_ = PlanetTopTab::Road;
    int site_baseline_level_ = 2;
    bool terrain_3d_modified_ = false;
    int active_brush_size_ = 0;
    int current_material_page_ = 0;
    bool reused_viewport_anchor_ = false;
    std::string active_island_id_;
    OrthoWorldMosaic mosaic_{};
};

} // namespace

// --------------------------- 公共几何与视觉函数实现 ---------------------------

Point world_cell_to_nav_grid_tile(WorldCell cell,
                                  int grid_gx_min,
                                  int grid_gz_min,
                                  int grid_height) noexcept {
    return Point{
        cell.gx - grid_gx_min,
        grid_gz_min + grid_height - 1 - cell.gz,
    };
}

WorldCell nav_grid_pos_to_world_cell(double tile_x,
                                     double tile_y,
                                     int grid_gx_min,
                                     int grid_gz_min,
                                     int grid_height) noexcept {
    const int col = static_cast<int>(std::floor(tile_x));
    const int row = static_cast<int>(std::floor(tile_y));
    return WorldCell{
        grid_gx_min + col,
        grid_gz_min + grid_height - 1 - row,
    };
}

std::optional<WorldCell> resolve_single_vertex_probe_from_open_area_diff(
    const std::vector<WorldCell>& before_open,
    const std::vector<WorldCell>& after_open,
    std::optional<WorldCell> expected_near) noexcept {
    if (before_open.empty()) return std::nullopt;
    std::set<std::pair<int, int>> after_set;
    for (const auto& c : after_open) {
        after_set.insert({c.gx, c.gz});
    }
    std::set<std::pair<int, int>> removed_set;
    for (const auto& c : before_open) {
        if (after_set.count({c.gx, c.gz}) == 0u) {
            removed_set.insert({c.gx, c.gz});
        }
    }
    if (removed_set.empty()) return std::nullopt;

    // 4-邻域连通域分解：将探针 4x4 差集与岛上巡游 NPC 移动造成的远端 3x3 干扰孔洞彻底隔离。
    std::set<std::pair<int, int>> visited;
    std::optional<WorldCell> best_v;
    int best_exact_4x4 = -1;
    double best_dist = 1e18;
    std::size_t best_area = 0u;
    constexpr int kDx[4] = {1, -1, 0, 0};
    constexpr int kDz[4] = {0, 0, 1, -1};
    for (const auto& seed : removed_set) {
        if (visited.count(seed) > 0u) continue;
        std::vector<std::pair<int, int>> q;
        q.push_back(seed);
        visited.insert(seed);
        int min_gx = seed.first, max_gx = seed.first;
        int min_gz = seed.second, max_gz = seed.second;
        for (std::size_t qi = 0; qi < q.size(); ++qi) {
            const auto [cx, cz] = q[qi];
            min_gx = std::min(min_gx, cx);
            max_gx = std::max(max_gx, cx);
            min_gz = std::min(min_gz, cz);
            max_gz = std::max(max_gz, cz);
            for (int d = 0; d < 4; ++d) {
                const std::pair<int, int> nb{cx + kDx[d], cz + kDz[d]};
                if (removed_set.count(nb) > 0u && visited.count(nb) == 0u) {
                    visited.insert(nb);
                    q.push_back(nb);
                }
            }
        }
        const std::size_t area = q.size();
        const int w = max_gx - min_gx + 1;
        const int h = max_gz - min_gz + 1;
        if (area < 4u || area > 36u || w < 3 || w > 6 || h < 3 || h > 6) continue;
        // 全局免走路模式（无先验 expected_near）下严格排除 3x3 (area<=9) 巡游 NPC 移动孔洞！
        if (!expected_near.has_value() && ((w < 4 && h < 4) || area < 10u)) continue;
        const WorldCell cand{min_gx + 2, min_gz + 2};
        const double dist = expected_near.has_value()
            ? std::hypot(static_cast<double>(cand.gx - expected_near->gx),
                         static_cast<double>(cand.gz - expected_near->gz))
            : 0.0;
        if (expected_near.has_value() && dist > 24.0) continue;
        const int exact_4x4 = (w == 4 && h == 4 && area == 16u) ? 1 : 0;
        if (!best_v.has_value() ||
            exact_4x4 > best_exact_4x4 ||
            (exact_4x4 == best_exact_4x4 &&
             (expected_near.has_value() ? (dist < best_dist - 1e-6) : (area > best_area)))) {
            best_v = cand;
            best_exact_4x4 = exact_4x4;
            best_dist = dist;
            best_area = area;
        }
    }
    return best_v;
}

std::optional<WorldCell> resolve_landmark_vertex_from_nvdb_diff(
    const std::vector<std::pair<WorldCell, float>>& before_heights,
    const std::vector<std::pair<WorldCell, float>>& after_heights,
    std::optional<WorldCell> expected_near) noexcept {
    if (before_heights.empty() && after_heights.empty()) return std::nullopt;
    std::map<std::pair<int, int>, float> bh, ah;
    for (const auto& [c, y] : before_heights) bh[{c.gx, c.gz}] = y;
    for (const auto& [c, y] : after_heights) ah[{c.gx, c.gz}] = y;

    std::set<std::pair<int, int>> changed;
    for (const auto& [k, y0] : bh) {
        auto it = ah.find(k);
        if (it == ah.end() || std::abs(it->second - y0) >= 0.35f) {
            changed.insert(k);
        }
    }
    for (const auto& [k, y1] : ah) {
        if (bh.find(k) == bh.end()) changed.insert(k);
    }
    if (changed.empty()) return std::nullopt;

    std::set<std::pair<int, int>> visited;
    std::optional<WorldCell> best_v;
    double best_dist = 1e18;
    std::size_t best_area = 0u;
    constexpr int kDx[4] = {1, -1, 0, 0};
    constexpr int kDz[4] = {0, 0, 1, -1};
    for (const auto& seed : changed) {
        if (visited.count(seed) > 0u) continue;
        std::vector<std::pair<int, int>> q;
        q.push_back(seed);
        visited.insert(seed);
        int min_gx = seed.first, max_gx = seed.first;
        int min_gz = seed.second, max_gz = seed.second;
        for (std::size_t qi = 0; qi < q.size(); ++qi) {
            const auto [cx, cz] = q[qi];
            min_gx = std::min(min_gx, cx); max_gx = std::max(max_gx, cx);
            min_gz = std::min(min_gz, cz); max_gz = std::max(max_gz, cz);
            for (int d = 0; d < 4; ++d) {
                const std::pair<int, int> nb{cx + kDx[d], cz + kDz[d]};
                if (changed.count(nb) > 0u && visited.count(nb) == 0u) {
                    visited.insert(nb);
                    q.push_back(nb);
                }
            }
        }
        const std::size_t area = q.size();
        const int w = max_gx - min_gx + 1;
        const int h = max_gz - min_gz + 1;
        if (area < 1u || area > 25u || w > 6 || h > 6) continue;
        // 奇偶统一精确中心公式：
        // - 奇数宽/高（如 [vx-1..vx+1]，w=3）：中点就是 (min+max)/2 == vx（绝不可再 +0.5 导致偏北 +1 格！）
        // - 偶数宽/高（如 [vx-1..vx]，w=2 或 [vx-2..vx+1]，w=4）：(min+max+1)/2 == vx（与 OpenArea 4x4 完全一致！）
        const WorldCell cand{
            (min_gx + max_gx + ((w % 2 == 0) ? 1 : 0)) / 2,
            (min_gz + max_gz + ((h % 2 == 0) ? 1 : 0)) / 2,
        };
        const double dist = expected_near.has_value()
            ? std::hypot(static_cast<double>(cand.gx - expected_near->gx),
                         static_cast<double>(cand.gz - expected_near->gz))
            : 0.0;
        if (expected_near.has_value() && dist > 24.0) continue;
        if (!best_v.has_value() ||
            (expected_near.has_value() ? (dist < best_dist - 1e-6) : (area > best_area))) {
            best_v = cand;
            best_dist = dist;
            best_area = area;
        }
    }
    return best_v;
}

std::optional<LiveCenterProbeCacheFiles> find_live_center_probe_cache_files(
    const std::vector<std::filesystem::path>& roots,
    int scene,
    std::string_view preferred_uid,
    std::optional<int> preferred_map_id) {
    namespace fs = std::filesystem;
    const std::string sc_head = std::to_string(scene) + "_";
    constexpr std::string_view kOaSuffix = "_OpenArea.bin";

    auto extract_uid = [](const std::string& dir_name) -> std::string {
        if (dir_name.size() <= 4u || dir_name.rfind("Uid_", 0) != 0) return {};
        const std::string digits = dir_name.substr(4u);
        for (char c : digits) {
            if (c < '0' || c > '9') return {};
        }
        return digits;
    };

    auto mtime_ticks_of = [](const fs::path& p) -> std::uint64_t {
        std::error_code ec;
        const auto ft = fs::last_write_time(p, ec);
        return ec ? 0u : static_cast<std::uint64_t>(ft.time_since_epoch().count());
    };

    std::optional<LiveCenterProbeCacheFiles> best;
    bool best_uid_match = false;
    bool best_has_nav = false;
    std::uint64_t best_ticks = 0u;

    auto scan_pair = [&](const fs::path& btid_uid_dir, const fs::path& nav_uid_dir, const std::string& uid) {
        std::error_code it_ec;
        if (!fs::is_directory(btid_uid_dir, it_ec)) return;
        for (const auto& entry : fs::directory_iterator(btid_uid_dir, it_ec)) {
            if (it_ec) break;
            std::error_code fe;
            if (!entry.is_regular_file(fe)) continue;
            const std::string fname = entry.path().filename().string();
            if (fname.size() <= sc_head.size() + kOaSuffix.size()) continue;
            if (fname.rfind(sc_head, 0) != 0) continue;
            if (fname.compare(fname.size() - kOaSuffix.size(), kOaSuffix.size(), kOaSuffix) != 0) continue;
            const std::string mid_str = fname.substr(sc_head.size(), fname.size() - sc_head.size() - kOaSuffix.size());
            if (mid_str.empty()) continue;
            char* endp = nullptr;
            const long mid_l = std::strtol(mid_str.c_str(), &endp, 10);
            if (endp == nullptr || *endp != '\0' || mid_l <= 0) continue;
            const int map_id = static_cast<int>(mid_l);
            if (preferred_map_id.has_value() && map_id != *preferred_map_id) continue;

            std::uint64_t ticks = mtime_ticks_of(entry.path());
            fs::path nav_best;
            std::uint64_t nav_best_ticks = 0u;
            const std::string nav_head = "navmesh_" + sc_head + mid_str + "_";
            std::error_code nec;
            if (fs::is_directory(nav_uid_dir, nec)) {
                for (const auto& nentry : fs::directory_iterator(nav_uid_dir, nec)) {
                    if (nec) break;
                    std::error_code nfe;
                    if (!nentry.is_regular_file(nfe)) continue;
                    const std::string nname = nentry.path().filename().string();
                    if (nname.size() <= nav_head.size() + 4u) continue;
                    if (nname.rfind(nav_head, 0) != 0) continue;
                    if (nname.compare(nname.size() - 4u, 4u, ".nav") != 0) continue;
                    const std::uint64_t nt = mtime_ticks_of(nentry.path());
                    if (nav_best.empty() || nt >= nav_best_ticks) {
                        nav_best = nentry.path();
                        nav_best_ticks = nt;
                    }
                }
            }
            if (nav_best_ticks > ticks) ticks = nav_best_ticks;
            const bool uid_match = (!preferred_uid.empty() && uid == preferred_uid);
            const bool has_nav = !nav_best.empty();

            const bool better =
                !best.has_value() ||
                (uid_match != best_uid_match ? uid_match
                 : (ticks != best_ticks ? (ticks > best_ticks)
                    : (has_nav && !best_has_nav)));
            if (better) {
                LiveCenterProbeCacheFiles cand{};
                cand.open_area_path = entry.path();
                cand.navmesh_path = nav_best;
                cand.uid = uid;
                cand.scene = scene;
                cand.map_id = map_id;
                cand.mtime_ticks = ticks;
                best = std::move(cand);
                best_uid_match = uid_match;
                best_has_nav = has_nav;
                best_ticks = ticks;
            }
        }
    };

    for (const auto& root : roots) {
        std::error_code ec;
        if (root.empty() || !fs::is_directory(root, ec)) continue;
        const fs::path btid_root = root / "BlockTerrainInfo";
        const fs::path nav_root = root / "Navmesh";
        if (fs::is_directory(btid_root, ec)) {
            for (const auto& uentry : fs::directory_iterator(btid_root, ec)) {
                if (ec) break;
                if (!uentry.is_directory(ec)) continue;
                const std::string uname = uentry.path().filename().string();
                const std::string uid = extract_uid(uname);
                if (uid.empty()) continue;
                scan_pair(uentry.path(), nav_root / uname, uid);
            }
        }
        ec.clear();
        for (const auto& uentry : fs::directory_iterator(root, ec)) {
            if (ec) break;
            if (!uentry.is_directory(ec)) continue;
            const std::string uname = uentry.path().filename().string();
            const std::string uid = extract_uid(uname);
            if (uid.empty()) continue;
            scan_pair(uentry.path() / "BlockTerrainInfo", uentry.path() / "Navmesh", uid);
        }
    }
    return best;
}

WorldCell choose_clean_staging_cell_from_open_area(
    WorldCell preferred_center,
    int min_gx,
    int max_gx,
    int min_gz,
    int max_gz,
    const std::vector<WorldCell>& open_area,
    const std::vector<std::pair<WorldCell, float>>& nvdb_heights,
    int required_build_level,
    const std::vector<WorldCell>& avoid_cells) noexcept {
    if (open_area.empty()) return preferred_center;
    std::set<std::pair<int, int>> oa_set;
    for (const auto& c : open_area) oa_set.insert({c.gx, c.gz});

    // 若提供 NVDB 实时高程与目标基线层，过滤掉非基线层的 OpenArea（例如已下挖的 1 层池底），
    // 防止在 2 层胶囊下把临时物理标定物放到 1 层路面成品上！
    if (required_build_level > 0 && !nvdb_heights.empty()) {
        std::map<std::pair<int, int>, float> hmap;
        for (const auto& [wc, h] : nvdb_heights) {
            hmap[{wc.gx, wc.gz}] = h;
        }
        const float target_y = static_cast<float>(required_build_level - 1) * 0.6f;
        std::set<std::pair<int, int>> level_filtered;
        for (const auto& key : oa_set) {
            const auto it = hmap.find(key);
            if (it == hmap.end() || std::abs(it->second - target_y) <= 0.25f) {
                level_filtered.insert(key);
            }
        }
        if (!level_filtered.empty()) {
            oa_set = std::move(level_filtered);
        }
    }

    std::set<std::pair<int, int>> avoid_set;
    for (const auto& c : avoid_cells) avoid_set.insert({c.gx, c.gz});

    auto count_5x5 = [&](int cx, int cz) -> int {
        int cnt = 0;
        for (int dz = -2; dz <= 2; ++dz) {
            for (int dx = -2; dx <= 2; ++dx) {
                if (oa_set.count({cx + dx, cz + dz}) > 0u) ++cnt;
            }
        }
        return cnt;
    };
    auto clear_of_avoid = [&](int cx, int cz, int pad) -> bool {
        if (avoid_set.empty()) return true;
        for (int dz = -pad; dz <= pad; ++dz) {
            for (int dx = -pad; dx <= pad; ++dx) {
                if (avoid_set.count({cx + dx, cz + dz}) > 0u) return false;
            }
        }
        return true;
    };

    auto count_7x7 = [&](int cx, int cz) -> int {
        int cnt = 0;
        for (int dz = -3; dz <= 3; ++dz) {
            for (int dx = -3; dx <= 3; ++dx) {
                if (oa_set.count({cx + dx, cz + dz}) > 0u) ++cnt;
            }
        }
        return cnt;
    };

    if (count_7x7(preferred_center.gx, preferred_center.gz) >= 45 &&
        clear_of_avoid(preferred_center.gx, preferred_center.gz, 2)) {
        return preferred_center;
    }

    auto search_box = [&](int bx0, int bx1, int bz0, int bz1, int min_5x5, int min_7x7, int avoid_pad,
                          bool require_avoid) -> std::optional<WorldCell> {
        std::optional<WorldCell> best;
        int best_cnt = -1;
        double best_dist = 1e18;
        for (int cz = bz0; cz <= bz1; ++cz) {
            for (int cx = bx0; cx <= bx1; ++cx) {
                const int cnt5 = count_5x5(cx, cz);
                if (cnt5 < min_5x5) continue;
                const int cnt7 = (min_7x7 > 0) ? count_7x7(cx, cz) : cnt5;
                if (min_7x7 > 0 && cnt7 < min_7x7) continue;
                if (require_avoid && !clear_of_avoid(cx, cz, avoid_pad)) continue;
                const double dist = std::hypot(static_cast<double>(cx - preferred_center.gx),
                                               static_cast<double>(cz - preferred_center.gz));
                if (!best.has_value() || dist < best_dist - 1e-6 ||
                    (std::abs(dist - best_dist) <= 1e-6 && cnt7 > best_cnt)) {
                    best_cnt = cnt7;
                    best_dist = dist;
                    best = WorldCell{cx, cz};
                }
            }
        }
        return best;
    };

    if (!avoid_set.empty()) {
        // 优先在蓝图盒内与「朝向岛屿中心 (416,208) 的内陆侧 8 格缓冲带」寻找 7x7 满平地：
        // 蓝图本身位于可建高原内，朝岛屿中心内缩绝不会冲出北/南/东/西海岸的黄虚线禁建区（例如 z>279 沙滩）！
        const int in_x0 = (min_gx >= nav::bpp::kWorldGridOriginGx) ? (min_gx - 8) : min_gx;
        const int in_x1 = (max_gx <= nav::bpp::kWorldGridOriginGx) ? (max_gx + 8) : max_gx;
        const int in_z0 = (min_gz >= nav::bpp::kWorldGridOriginGz) ? (min_gz - 8) : min_gz;
        const int in_z1 = (max_gz <= nav::bpp::kWorldGridOriginGz) ? (max_gz + 8) : max_gz;
        if (auto p = search_box(min_gx, max_gx, min_gz, max_gz, 25, 0, 2, true); p.has_value()) return *p;
        if (auto p = search_box(in_x0, in_x1, in_z0, in_z1, 25, 0, 2, true); p.has_value()) return *p;
        if (auto p = search_box(in_x0, in_x1, in_z0, in_z1, 23, 0, 1, true); p.has_value()) return *p;
        if (auto p = search_box(in_x0, in_x1, in_z0, in_z1, 20, 0, 0, true); p.has_value()) return *p;
        // 仅当内陆侧全被占满时，才退回四向 6 格缓冲带搜索
        const int ex0 = min_gx - 6;
        const int ex1 = max_gx + 6;
        const int ez0 = min_gz - 6;
        const int ez1 = max_gz + 6;
        if (auto p = search_box(ex0, ex1, ez0, ez1, 25, 46, 2, true); p.has_value()) return *p;
        if (auto p = search_box(ex0, ex1, ez0, ez1, 23, 42, 1, true); p.has_value()) return *p;
        if (auto p = search_box(ex0, ex1, ez0, ez1, 20, 0, 0, true); p.has_value()) return *p;
    }

    WorldCell best = preferred_center;
    int best_cnt = count_5x5(preferred_center.gx, preferred_center.gz);
    double best_dist = 1e18;
    const int x0 = std::min(min_gx + 2, max_gx);
    const int x1 = std::max(max_gx - 2, min_gx);
    const int z0 = std::min(min_gz + 2, max_gz);
    const int z1 = std::max(max_gz - 2, min_gz);
    for (int cz = z0; cz <= z1; ++cz) {
        for (int cx = x0; cx <= x1; ++cx) {
            const int cnt = count_5x5(cx, cz);
            if (cnt < 20) continue;
            const double dist = std::hypot(static_cast<double>(cx - preferred_center.gx),
                                           static_cast<double>(cz - preferred_center.gz));
            if (cnt > best_cnt || (cnt == best_cnt && dist < best_dist - 1e-6)) {
                best_cnt = cnt;
                best_dist = dist;
                best = WorldCell{cx, cz};
            }
        }
    }
    return best;
}

bool is_valid_ortho_pan_step_magnitude(
    double ortho_mag,
    double exp_cells_mag,
    double step_exp_err,
    double r1,
    double r2,
    double cos_theta,
    bool joystick_calibrated) noexcept {
    // 标定后同轴 -1 格周期混叠防线（常见于一键换材覆铺已有同色砖列）：
    // - 周期砖别名必定伴随高旁瓣 r2（margin = r1 - r2 较小），必须保持 >= 0.55 * exp；
    // - 若为极高置信唯一非周期峰（r1 >= 0.90 且 margin >= 0.22 且方向高度共线 cos >= 0.90），
    //   说明是触控略短导致的真实短距移镜（如 0.40 vs 1.25 格），放宽下限至 0.22 * exp，避免凭空叠加开环漂移！
    const bool unique_nonperiodic_partial =
        (r1 >= 0.90 && (r1 - r2) >= 0.22 && cos_theta >= 0.90);
    const double min_mag_ratio =
        (joystick_calibrated && step_exp_err > 0.65)
            ? (unique_nonperiodic_partial ? 0.22 : 0.55)
            : 0.15;
    return ortho_mag >= min_mag_ratio * exp_cells_mag &&
           ortho_mag <= 3.2 * std::max(0.6, exp_cells_mag);
}

std::optional<WhiteLineStampSlotMapping> resolve_white_line_stamp_slot(
    std::string_view stamp_id) noexcept {
    if (stamp_id == "line_v" || stamp_id == "│") return WhiteLineStampSlotMapping{0, 0};
    if (stamp_id == "line_h" || stamp_id == "─") return WhiteLineStampSlotMapping{0, 1};
    if (stamp_id == "tee_e" || stamp_id == "├") return WhiteLineStampSlotMapping{1, 0};
    if (stamp_id == "tee_s" || stamp_id == "┬") return WhiteLineStampSlotMapping{1, 1};
    if (stamp_id == "tee_w" || stamp_id == "┤") return WhiteLineStampSlotMapping{1, 2};
    if (stamp_id == "tee_n" || stamp_id == "┴") return WhiteLineStampSlotMapping{1, 3};
    if (stamp_id == "cross" || stamp_id == "┼") return WhiteLineStampSlotMapping{2, 0};
    if (stamp_id == "corner_se" || stamp_id == "┌") return WhiteLineStampSlotMapping{3, 0};
    if (stamp_id == "corner_sw" || stamp_id == "┐") return WhiteLineStampSlotMapping{3, 1};
    if (stamp_id == "corner_nw" || stamp_id == "┘") return WhiteLineStampSlotMapping{3, 2};
    if (stamp_id == "corner_ne" || stamp_id == "└") return WhiteLineStampSlotMapping{3, 3};
    if (stamp_id == "arc_se" || stamp_id == "╭") return WhiteLineStampSlotMapping{4, 0};
    if (stamp_id == "arc_sw" || stamp_id == "╮") return WhiteLineStampSlotMapping{4, 1};
    if (stamp_id == "arc_nw" || stamp_id == "╯") return WhiteLineStampSlotMapping{4, 2};
    if (stamp_id == "arc_ne" || stamp_id == "╰") return WhiteLineStampSlotMapping{4, 3};
    return std::nullopt;
}

bool fit_road_viewport_homography(
    const std::vector<std::pair<std::pair<double, double>, std::pair<double, double>>>& world_rel_to_px,
    std::array<double, 9>& out_h,
    std::array<double, 9>& out_inv_h,
    double& out_rms_px) noexcept {
    if (world_rel_to_px.size() < 4u) return false;

    // 规范方程 (A^T A) * h = A^T b，8 未知数 (h0..h7, h8=1) 最小二乘解
    double ata[8][8] = {};
    double atb[8] = {};
    for (const auto& [wpt, spt] : world_rel_to_px) {
        const double x = wpt.first;
        const double y = wpt.second;
        const double u = spt.first;
        const double v = spt.second;
        const double r1[8] = {x, y, 1.0, 0.0, 0.0, 0.0, -u * x, -u * y};
        const double r2[8] = {0.0, 0.0, 0.0, x, y, 1.0, -v * x, -v * y};
        for (int i = 0; i < 8; ++i) {
            atb[i] += r1[i] * u + r2[i] * v;
            for (int j = 0; j < 8; ++j) {
                ata[i][j] += r1[i] * r1[j] + r2[i] * r2[j];
            }
        }
    }
    // 极微 Tikhonov 稳定项防止近线性共面奇异
    for (int i = 0; i < 8; ++i) ata[i][i] += 1e-10;

    double aug[8][9] = {};
    for (int i = 0; i < 8; ++i) {
        for (int j = 0; j < 8; ++j) aug[i][j] = ata[i][j];
        aug[i][8] = atb[i];
    }
    for (int col = 0; col < 8; ++col) {
        int piv = col;
        double best = std::abs(aug[col][col]);
        for (int r = col + 1; r < 8; ++r) {
            if (std::abs(aug[r][col]) > best) {
                best = std::abs(aug[r][col]);
                piv = r;
            }
        }
        if (best < 1e-12) return false;
        if (piv != col) {
            for (int j = col; j < 9; ++j) std::swap(aug[col][j], aug[piv][j]);
        }
        const double diag = aug[col][col];
        for (int j = col; j < 9; ++j) aug[col][j] /= diag;
        for (int r = 0; r < 8; ++r) {
            if (r == col) continue;
            const double f = aug[r][col];
            for (int j = col; j < 9; ++j) aug[r][j] -= f * aug[col][j];
        }
    }

    std::array<double, 9> h{};
    for (int i = 0; i < 8; ++i) {
        if (!std::isfinite(aug[i][8])) return false;
        h[static_cast<std::size_t>(i)] = aug[i][8];
    }
    h[8] = 1.0;

    // 计算 3x3 逆矩阵 H^-1
    const double det = h[0] * (h[4] * h[8] - h[5] * h[7]) -
                       h[1] * (h[3] * h[8] - h[5] * h[6]) +
                       h[2] * (h[3] * h[7] - h[4] * h[6]);
    if (!std::isfinite(det) || std::abs(det) < 1e-9) return false;
    const double inv_det = 1.0 / det;
    std::array<double, 9> inv{
        (h[4] * h[8] - h[5] * h[7]) * inv_det,
        (h[2] * h[7] - h[1] * h[8]) * inv_det,
        (h[1] * h[5] - h[2] * h[4]) * inv_det,
        (h[5] * h[6] - h[3] * h[8]) * inv_det,
        (h[0] * h[8] - h[2] * h[6]) * inv_det,
        (h[2] * h[3] - h[0] * h[5]) * inv_det,
        (h[3] * h[7] - h[4] * h[6]) * inv_det,
        (h[1] * h[6] - h[0] * h[7]) * inv_det,
        (h[0] * h[4] - h[1] * h[3]) * inv_det,
    };

    double sum_sq = 0.0;
    for (const auto& [wpt, spt] : world_rel_to_px) {
        const double denom = h[6] * wpt.first + h[7] * wpt.second + h[8];
        if (std::abs(denom) < 1e-6) return false;
        const double pu = (h[0] * wpt.first + h[1] * wpt.second + h[2]) / denom;
        const double pv = (h[3] * wpt.first + h[4] * wpt.second + h[5]) / denom;
        const double du = pu - spt.first;
        const double dv = pv - spt.second;
        sum_sq += du * du + dv * dv;
    }
    out_h = h;
    out_inv_h = inv;
    out_rms_px = std::sqrt(sum_sq / static_cast<double>(world_rel_to_px.size()));
    return std::isfinite(out_rms_px);
}

Point RoadViewportCalibration::world_to_screen(WorldCell cell) const noexcept {
    if (has_homography) {
        const double rx = static_cast<double>(cell.gx) - cam_anchor_gx;
        const double rz = static_cast<double>(cell.gz) - cam_anchor_gz;
        const double denom = homography[6] * rx + homography[7] * rz + homography[8];
        if (std::abs(denom) > 1e-6) {
            const double sx = (homography[0] * rx + homography[1] * rz + homography[2]) / denom;
            const double sy = (homography[3] * rx + homography[4] * rz + homography[5]) / denom;
            return Point{static_cast<int>(std::lround(sx)), static_cast<int>(std::lround(sy))};
        }
    }
    // world-cell-v1：gx 向东递增 (+x)，gz 向北递增 (屏幕向上即 -y)。
    const double dx = static_cast<double>(cell.gx - anchor_cell.gx) * cell_w_px;
    const double dy = -static_cast<double>(cell.gz - anchor_cell.gz) * cell_h_px;
    return Point{
        static_cast<int>(std::lround(anchor_px_x + dx)),
        static_cast<int>(std::lround(anchor_px_y + dy)),
    };
}

Point RoadViewportCalibration::world_to_screen_at_level(WorldCell cell, int build_level) const noexcept {
    const Point base = world_to_screen(cell);
    const int dl = build_level - reference_build_level;
    if (dl == 0) {
        return base;
    }
    const double scale_x = std::clamp(1.0 + static_cast<double>(dl) * elevation_parallax_x_scale_per_level, 0.75, 1.30);
    const double sx = 640.0 + (static_cast<double>(base.x) - 640.0) * scale_x;
    const double sy = static_cast<double>(base.y) + static_cast<double>(dl) * elevation_parallax_y_px_per_level;
    return Point{static_cast<int>(std::lround(sx)), static_cast<int>(std::lround(sy))};
}

Point RoadViewportCalibration::world_vertex_to_screen_at_level(WorldCell vertex, int build_level) const noexcept {
    Point base{};
    if (has_homography) {
        const double rx = (static_cast<double>(vertex.gx) - 0.5) - cam_anchor_gx;
        const double rz = (static_cast<double>(vertex.gz) - 0.5) - cam_anchor_gz;
        const double denom = homography[6] * rx + homography[7] * rz + homography[8];
        if (std::abs(denom) > 1e-6) {
            const double sx = (homography[0] * rx + homography[1] * rz + homography[2]) / denom;
            const double sy = (homography[3] * rx + homography[4] * rz + homography[5]) / denom;
            base = Point{static_cast<int>(std::lround(sx)), static_cast<int>(std::lround(sy))};
        } else {
            base = world_to_screen(vertex);
        }
    } else {
        const double dx = (static_cast<double>(vertex.gx - anchor_cell.gx) - 0.5) * cell_w_px;
        const double dy = -(static_cast<double>(vertex.gz - anchor_cell.gz) - 0.5) * cell_h_px;
        base = Point{
            static_cast<int>(std::lround(anchor_px_x + dx)),
            static_cast<int>(std::lround(anchor_px_y + dy)),
        };
    }
    const int dl = build_level - reference_build_level;
    if (dl == 0) {
        return base;
    }
    const double scale_x = std::clamp(1.0 + static_cast<double>(dl) * elevation_parallax_x_scale_per_level, 0.75, 1.30);
    const double sx = 640.0 + (static_cast<double>(base.x) - 640.0) * scale_x;
    const double sy = static_cast<double>(base.y) + static_cast<double>(dl) * elevation_parallax_y_px_per_level;
    return Point{static_cast<int>(std::lround(sx)), static_cast<int>(std::lround(sy))};
}

std::optional<std::pair<double, double>> RoadViewportCalibration::screen_to_world_rel(
    double sx, double sy) const noexcept {
    if (!has_homography) {
        if (cell_w_px < 1.0 || cell_h_px < 1.0) return std::nullopt;
        return std::make_pair((sx - anchor_px_x) / cell_w_px, -(sy - anchor_px_y) / cell_h_px);
    }
    const double denom = inv_homography[6] * sx + inv_homography[7] * sy + inv_homography[8];
    if (std::abs(denom) < 1e-9) return std::nullopt;
    const double rx = (inv_homography[0] * sx + inv_homography[1] * sy + inv_homography[2]) / denom;
    const double rz = (inv_homography[3] * sx + inv_homography[4] * sy + inv_homography[5]) / denom;
    if (!std::isfinite(rx) || !std::isfinite(rz)) return std::nullopt;
    return std::make_pair(rx, rz);
}

std::optional<std::pair<double, double>> RoadViewportCalibration::screen_to_world_rel_at_level(
    double sx, double sy, int build_level) const noexcept {
    const int dl = build_level - reference_build_level;
    if (dl == 0) {
        return screen_to_world_rel(sx, sy);
    }
    const double scale_x = std::clamp(1.0 + static_cast<double>(dl) * elevation_parallax_x_scale_per_level, 0.75, 1.30);
    const double base_sx = 640.0 + (sx - 640.0) / scale_x;
    const double base_sy = sy - static_cast<double>(dl) * elevation_parallax_y_px_per_level;
    return screen_to_world_rel(base_sx, base_sy);
}

Rect RoadViewportCalibration::safe_rect_for_brush(const Rect& viewport,
                                                  int brush_size,
                                                  int margin_px) const noexcept {
    const double half_b = 0.5 * static_cast<double>(std::max(1, brush_size));
    const int inset_x = static_cast<int>(std::ceil(half_b * cell_w_px)) + margin_px;
    const int inset_y = static_cast<int>(std::ceil(half_b * cell_h_px)) + margin_px;
    const int x0 = viewport.x + inset_x;
    const int y0 = viewport.y + inset_y;
    const int w = std::max(1, viewport.w - inset_x * 2);
    const int h = std::max(1, viewport.h - inset_y * 2);
    return Rect{x0, y0, w, h};
}

std::vector<RoadMaterialEntry> load_road_material_catalog(const ResourceResolver* resolver) {
    if (resolver != nullptr) {
        if (const auto path = resolver->resolve_data("blueprint/road_materials.json"); path.has_value()) {
            if (const auto raw = read_small_text_file(*path, 512u * 1024u); raw.has_value()) {
                const auto parsed = parse_json(*raw);
                if (parsed.ok() && parsed.value.is_object()) {
                    if (const auto* arr = parsed.value.find("materials"); arr != nullptr && arr->is_array()) {
                        std::vector<RoadMaterialEntry> out;
                        for (const auto& m : arr->as_array()) {
                            if (!m.is_object()) continue;
                            RoadMaterialEntry entry{};
                            if (const auto* v = m.find("id"); v && v->is_string()) entry.id = v->as_string();
                            if (entry.id.empty()) continue;
                            if (const auto* v = m.find("index"); v && v->is_number()) entry.index = v->as_int();
                            if (const auto* v = m.find("csv_code"); v && v->is_string()) entry.csv_code = v->as_string();
                            if (const auto* v = m.find("name_zh"); v && v->is_string()) entry.name_zh = v->as_string();
                            if (const auto* v = m.find("name_en"); v && v->is_string()) entry.name_en = v->as_string();
                            if (const auto* v = m.find("color_group"); v && v->is_string()) entry.color_group = v->as_string();
                            if (const auto* a = m.find("aliases"); a && a->is_array()) {
                                for (const auto& al : a->as_array()) {
                                    if (al.is_string() && !al.as_string().empty()) {
                                        entry.aliases.push_back(al.as_string());
                                    }
                                }
                            }
                            if (const auto* lk = m.find("local_road_key"); lk && lk->is_string() && !lk->as_string().empty()) {
                                entry.aliases.push_back(lk->as_string());
                            }
                            out.push_back(std::move(entry));
                        }
                        if (!out.empty()) {
                            return out;
                        }
                    }
                }
            }
        }
    }
    return built_in_road_materials();
}

std::optional<RoadMaterialEntry> resolve_road_material_text(
    std::string_view raw_text,
    const std::vector<RoadMaterialEntry>& catalog) {
    const std::string cleaned = strip_spaces_and_punct(raw_text);
    if (cleaned.empty()) return std::nullopt;
    const std::string lower = common::to_lower_ascii(cleaned);

    // 第 1 轮：精确匹配（ID / 中文名 / 英文名 / 别名 / CSV 码）
    for (const auto& m : catalog) {
        if (cleaned == m.name_zh || lower == common::to_lower_ascii(m.id) ||
            lower == common::to_lower_ascii(strip_spaces_and_punct(m.name_en)) ||
            lower == common::to_lower_ascii(m.csv_code)) {
            return m;
        }
        for (const auto& al : m.aliases) {
            if (cleaned == strip_spaces_and_punct(al) || lower == common::to_lower_ascii(al)) {
                return m;
            }
        }
    }

    // 第 2 轮：包含匹配（容忍 OCR 框带入前后杂字，例如 "复古街区路" 匹配含其子串的长文本）
    const RoadMaterialEntry* best = nullptr;
    std::size_t best_len = 0u;
    for (const auto& m : catalog) {
        if (!m.name_zh.empty() && cleaned.find(m.name_zh) != std::string::npos && m.name_zh.size() > best_len) {
            best = &m;
            best_len = m.name_zh.size();
        }
        for (const auto& al : m.aliases) {
            const std::string al_clean = strip_spaces_and_punct(al);
            if (al_clean.size() >= 6u && cleaned.find(al_clean) != std::string::npos && al_clean.size() > best_len) {
                best = &m;
                best_len = al_clean.size();
            }
        }
    }
    if (best != nullptr) return *best;
    return std::nullopt;
}

bool has_gold_selection_frame(const ImageView& frame, Point slot_center, int box_w, int box_h) {
    if (frame.empty() || frame.channels() < 3 || box_w < 20 || box_h < 20) return false;
    const int x0 = std::max(0, slot_center.x - box_w / 2);
    const int y0 = std::max(0, slot_center.y - box_h / 2);
    const int x1 = std::min(frame.width() - 1, slot_center.x + box_w / 2);
    const int y1 = std::min(frame.height() - 1, slot_center.y + box_h / 2);
    if (x1 - x0 < 16 || y1 - y0 < 16) return false;

    constexpr int kBorderBand = 8;
    int total_border = 0;
    int gold_hits = 0;
    const int ch = frame.channels();
    for (int y = y0; y <= y1; ++y) {
        const bool on_tb = (y - y0 < kBorderBand) || (y1 - y < kBorderBand);
        const std::uint8_t* row = frame.row(y);
        for (int x = x0; x <= x1; ++x) {
            const bool on_lr = (x - x0 < kBorderBand) || (x1 - x < kBorderBand);
            if (!on_tb && !on_lr) continue;
            ++total_border;
            const std::uint8_t* px = row + x * ch;
            if (is_gold_hsv(bgr_to_hsv(px[0], px[1], px[2]))) {
                ++gold_hits;
            }
        }
    }
    return total_border > 0 && (static_cast<double>(gold_hits) / static_cast<double>(total_border)) >= 0.14;
}

bool is_right_action_button_lit(const ImageView& frame, Point center, int radius) {
    if (frame.empty() || frame.channels() < 3 || radius < 6) return false;
    const int x0 = std::max(0, center.x - radius);
    const int y0 = std::max(0, center.y - radius);
    const int x1 = std::min(frame.width() - 1, center.x + radius);
    const int y1 = std::min(frame.height() - 1, center.y + radius);
    const int r2 = radius * radius;
    int disk_px = 0;
    int cream_px = 0;
    const int ch = frame.channels();
    for (int y = y0; y <= y1; ++y) {
        const int dy = y - center.y;
        const std::uint8_t* row = frame.row(y);
        for (int x = x0; x <= x1; ++x) {
            const int dx = x - center.x;
            if (dx * dx + dy * dy > r2) continue;
            ++disk_px;
            const std::uint8_t* px = row + x * ch;
            if (is_cream_lit_hsv(bgr_to_hsv(px[0], px[1], px[2]))) {
                ++cream_px;
            }
        }
    }
    // 实测 MuMu 点亮圆钮约 1834~2104 像素（占比 > 72%），未点亮为 0（< 15%）；阈值取 48% 兼顾高鲁棒。
    return disk_px > 0 && (static_cast<double>(cream_px) / static_cast<double>(disk_px)) >= 0.48;
}

PreviewProbeResult probe_road_preview_box(const ImageView& frame,
                                          Point expected_center,
                                          int search_radius_x,
                                          int search_radius_y) {
    PreviewProbeResult out{};
    if (frame.empty() || frame.channels() < 3) return out;
    const int x0 = std::max(0, expected_center.x - search_radius_x);
    const int y0 = std::max(0, expected_center.y - search_radius_y);
    const int x1 = std::min(frame.width() - 1, expected_center.x + search_radius_x);
    const int y1 = std::min(frame.height() - 1, expected_center.y + search_radius_y);
    if (x1 <= x0 || y1 <= y0) return out;

    const int ch = frame.channels();
    const int win_w = x1 - x0 + 1;
    const int win_h = y1 - y0 + 1;
    std::vector<std::uint8_t> green_mask(static_cast<std::size_t>(win_w) * static_cast<std::size_t>(win_h), 0u);
    int rmin_x = x1, rmax_x = x0, rmin_y = y1, rmax_y = y0;

    // 仅在紧贴目标格中心的局部核区统计红色阻挡像素，避免大搜索窗纳入邻格已铺红砖造成假阻挡。
    const int core_rx = std::min(search_radius_x, std::max(44, search_radius_x * 2 / 3));
    const int core_ry = std::min(search_radius_y, std::max(36, search_radius_y * 2 / 3));
    const int cx0 = std::max(x0, expected_center.x - core_rx);
    const int cx1 = std::min(x1, expected_center.x + core_rx);
    const int cy0 = std::max(y0, expected_center.y - core_ry);
    const int cy1 = std::min(y1, expected_center.y + core_ry);

    for (int y = y0; y <= y1; ++y) {
        const std::uint8_t* row = frame.row(y);
        const bool in_core_y = (y >= cy0 && y <= cy1);
        const std::size_t row_off = static_cast<std::size_t>(y - y0) * static_cast<std::size_t>(win_w);
        for (int x = x0; x <= x1; ++x) {
            const std::uint8_t* px = row + x * ch;
            const HsvPixel hsv = bgr_to_hsv(px[0], px[1], px[2]);
            if (is_green_preview_hsv(hsv)) {
                ++out.green_pixels;
                green_mask[row_off + static_cast<std::size_t>(x - x0)] = 1u;
            } else if (in_core_y && x >= cx0 && x <= cx1 && is_red_blocked_hsv(hsv)) {
                ++out.red_pixels;
                if (x < rmin_x) rmin_x = x;
                if (x > rmax_x) rmax_x = x;
                if (y < rmin_y) rmin_y = y;
                if (y > rmax_y) rmax_y = y;
            }
        }
    }

    const int total_colored = out.green_pixels + out.red_pixels;
    if (total_colored < 180) {
        return out;
    }
    out.red_overlap_ratio = static_cast<double>(out.red_pixels) / static_cast<double>(total_colored);
    // 与电脑端 road_topdown_vision.py 一致：红/橙阻挡像素占比 >= 0.08 强制判 blocked（零强铺障碍）。
    if (out.red_overlap_ratio >= 0.08 && out.red_pixels >= 120) {
        out.found = true;
        out.blocked = true;
        out.bbox = Rect{rmin_x, rmin_y, rmax_x - rmin_x + 1, rmax_y - rmin_y + 1};
        out.center = Point{(rmin_x + rmax_x) / 2, (rmin_y + rmax_y) / 2};
        return out;
    }
    if (out.green_pixels >= 180) {
        // 8-邻域连通域提取：剔除搜索窗边角散落的绿花茎/草叶/树丛，防止把 74x60 预览框撑大成 100x69 污染单应标定。
        struct GreenComp {
            int area = 0;
            int min_x = 0, max_x = 0, min_y = 0, max_y = 0;
        };
        std::vector<std::uint8_t> visited(green_mask.size(), 0u);
        std::vector<int> q;
        q.reserve(1024);
        std::vector<GreenComp> comps;
        int max_area = 0;
        for (int ly = 0; ly < win_h; ++ly) {
            for (int lx = 0; lx < win_w; ++lx) {
                const int start = ly * win_w + lx;
                if (!green_mask[static_cast<std::size_t>(start)] || visited[static_cast<std::size_t>(start)]) continue;
                visited[static_cast<std::size_t>(start)] = 1u;
                q.clear();
                q.push_back(start);
                GreenComp comp{0, lx, lx, ly, ly};
                for (std::size_t qi = 0; qi < q.size(); ++qi) {
                    const int cur = q[qi];
                    const int cy = cur / win_w;
                    const int cx = cur - cy * win_w;
                    ++comp.area;
                    if (cx < comp.min_x) comp.min_x = cx;
                    if (cx > comp.max_x) comp.max_x = cx;
                    if (cy < comp.min_y) comp.min_y = cy;
                    if (cy > comp.max_y) comp.max_y = cy;
                    for (int dy = -1; dy <= 1; ++dy) {
                        const int ny = cy + dy;
                        if (ny < 0 || ny >= win_h) continue;
                        for (int dx = -1; dx <= 1; ++dx) {
                            if (dx == 0 && dy == 0) continue;
                            const int nx = cx + dx;
                            if (nx < 0 || nx >= win_w) continue;
                            const int ni = ny * win_w + nx;
                            if (green_mask[static_cast<std::size_t>(ni)] && !visited[static_cast<std::size_t>(ni)]) {
                                visited[static_cast<std::size_t>(ni)] = 1u;
                                q.push_back(ni);
                            }
                        }
                    }
                }
                if (comp.area >= 90) {
                    if (comp.area > max_area) max_area = comp.area;
                    comps.push_back(comp);
                }
            }
        }
        const GreenComp* best_comp = nullptr;
        double best_dist = 1e9;
        const int min_accept_area = std::max(160, static_cast<int>(std::lround(max_area * 0.35)));
        for (const GreenComp& c : comps) {
            if (c.area < min_accept_area) continue;
            const double c_x = static_cast<double>(x0 + (c.min_x + c.max_x) * 0.5);
            const double c_y = static_cast<double>(y0 + (c.min_y + c.max_y) * 0.5);
            const double d = std::hypot(c_x - static_cast<double>(expected_center.x),
                                        c_y - static_cast<double>(expected_center.y));
            if (best_comp == nullptr || d < best_dist - 1e-6 ||
                (std::abs(d - best_dist) <= 1e-6 && c.area > best_comp->area)) {
                best_comp = &c;
                best_dist = d;
            }
        }
        if (best_comp != nullptr && best_comp->max_x > best_comp->min_x && best_comp->max_y > best_comp->min_y) {
            const int gx0 = x0 + best_comp->min_x;
            const int gx1 = x0 + best_comp->max_x;
            const int gy0 = y0 + best_comp->min_y;
            const int gy1 = y0 + best_comp->max_y;
            out.found = true;
            out.blocked = false;
            out.green_pixels = best_comp->area;
            out.bbox = Rect{gx0, gy0, gx1 - gx0 + 1, gy1 - gy0 + 1};
            out.center = Point{(gx0 + gx1) / 2, (gy0 + gy1) / 2};
        }
    }
    return out;
}

double compute_patch_mad(const ImageView& before, const ImageView& after, const Rect& roi) {
    if (before.empty() || after.empty() || before.channels() < 3 || after.channels() < 3) return 0.0;
    const int w = std::min(before.width(), after.width());
    const int h = std::min(before.height(), after.height());
    const Rect r = roi.clamped(w, h);
    if (r.empty()) return 0.0;

    double sum_abs = 0.0;
    const std::size_t count = static_cast<std::size_t>(r.w) * static_cast<std::size_t>(r.h) * 3u;
    const int cb = before.channels();
    const int ca = after.channels();
    for (int y = r.y; y < r.y + r.h; ++y) {
        const std::uint8_t* rb = before.row(y);
        const std::uint8_t* ra = after.row(y);
        for (int x = r.x; x < r.x + r.w; ++x) {
            const std::uint8_t* pb = rb + x * cb;
            const std::uint8_t* pa = ra + x * ca;
            sum_abs += std::abs(static_cast<int>(pb[0]) - static_cast<int>(pa[0])) +
                       std::abs(static_cast<int>(pb[1]) - static_cast<int>(pa[1])) +
                       std::abs(static_cast<int>(pb[2]) - static_cast<int>(pa[2]));
        }
    }
    return count > 0u ? (sum_abs / static_cast<double>(count)) : 0.0;
}

bool is_valid_mosaic_slam_match(double jump_cells,
                                double r1,
                                double r2,
                                bool tight_window) noexcept {
    const double margin = r1 - r2;
    if (jump_cells > 0.55) {
        return tight_window
                   ? (r1 >= 0.90 && margin >= 0.16)
                   : (r1 >= 0.82 && margin >= 0.14);
    }
    auto small_peak_ok = [&](double min_r1, double min_margin) noexcept -> bool {
        if (r1 < min_r1) return false;
        if (margin >= min_margin) return true;
        if (r1 >= 0.90) {
            const double err1 = std::max(1e-4, 1.0 - r1);
            const double err2 = std::max(1e-4, 1.0 - r2);
            return (err2 / err1) >= 1.35 && margin >= 0.012;
        }
        return false;
    };
    return small_peak_ok(0.76, 0.04) || small_peak_ok(0.68, 0.09);
}

bool is_ortho_zero_motion_dominant(double d_cam_gx,
                                   double d_cam_gz,
                                   double r1,
                                   double r2) noexcept {
    return std::hypot(d_cam_gx, d_cam_gz) <= 0.14 &&
           r1 >= 0.58 &&
           (r1 - r2) >= 0.08;
}

std::optional<std::pair<double, double>> measure_camera_shift_px(const ImageView& before,
                                                                 const ImageView& after) {
    if (before.empty() || after.empty() || before.channels() < 3 || after.channels() < 3) return std::nullopt;
    if (before.width() < 800 || before.height() < 500 || after.width() < 800 || after.height() < 500) {
        return std::nullopt;
    }

    const int cb = before.channels();
    const int ca = after.channels();

    // 双通道共识配准：通道 A（中心 260x130 大块，避开左摇杆区 x<240，搜索 X ±180 / Y ±90）
    // 与通道 B（6 空间独立子块内点中位数，每块屏蔽绿/红光标）交叉核验，兼顾拼豆周期抗混叠与纯雪/弱纹理稳健性。
    std::optional<std::pair<double, double>> wide_cand;
    double wide_score = 0.0;
    {
        constexpr int kScale = 2;
        constexpr int kTplX0 = 510;
        constexpr int kTplY0 = 205;
        constexpr int kTplW = 260;
        constexpr int kTplH = 130;
        const int ax0 = 330;
        const int ay0 = 115;
        const int ax1 = std::min(after.width(), 950);
        const int ay1 = std::min(after.height(), 425);
        const int tw = kTplW / kScale;
        const int th = kTplH / kScale;
        const int aw = (ax1 - ax0) / kScale;
        const int ah = (ay1 - ay0) / kScale;
        if (tw >= 16 && th >= 12 && aw > tw && ah > th &&
            kTplX0 + kTplW <= before.width() && kTplY0 + kTplH <= before.height()) {
            Image tpl(tw, th, PixelFormat::Gray8);
            double tsum = 0.0, tsq = 0.0;
            int cursor_px = 0;
            for (int y = 0; y < th; ++y) {
                const std::uint8_t* src = before.row(kTplY0 + y * kScale);
                std::uint8_t* dst = tpl.row(y);
                for (int x = 0; x < tw; ++x) {
                    const std::uint8_t* p = src + (kTplX0 + x * kScale) * cb;
                    const HsvPixel hsv = bgr_to_hsv(p[0], p[1], p[2]);
                    if (is_green_preview_hsv(hsv) || is_red_blocked_hsv(hsv)) {
                        ++cursor_px;
                    }
                    const std::uint8_t v = static_cast<std::uint8_t>((p[0] + 2 * p[1] + p[2]) >> 2);
                    dst[x] = v;
                    tsum += v;
                    tsq += static_cast<double>(v) * static_cast<double>(v);
                }
            }
            const double tn = static_cast<double>(tw * th);
            const double tstd = std::sqrt(std::max(0.0, tsq / tn - (tsum / tn) * (tsum / tn)));
            if (tstd >= 3.0 && cursor_px < (tw * th) / 8) {
                Image wide(aw, ah, PixelFormat::Gray8);
                for (int y = 0; y < ah; ++y) {
                    const std::uint8_t* src = after.row(ay0 + y * kScale);
                    std::uint8_t* dst = wide.row(y);
                    for (int x = 0; x < aw; ++x) {
                        const std::uint8_t* p = src + (ax0 + x * kScale) * ca;
                        dst[x] = static_cast<std::uint8_t>((p[0] + 2 * p[1] + p[2]) >> 2);
                    }
                }
                const MatchResult wm = match_template_best(wide.view(), tpl.view(), MatchMethod::CCoeffNormed);
                if (wm.valid && wm.score >= 0.72) {
                    const double dx = static_cast<double>(ax0 + wm.location.x * kScale - kTplX0);
                    const double dy = static_cast<double>(ay0 + wm.location.y * kScale - kTplY0);
                    wide_cand = std::make_pair(dx, dy);
                    wide_score = wm.score;
                }
            }
        }
    }

    // 通道 B：6 子块中位数抗遮挡配准（逐块屏蔽绿/红光标并要求 >=2 空间独立内点一致）
    static constexpr std::array<int, 3> kCentersX = {400, 630, 860};
    static constexpr std::array<int, 2> kCentersY = {245, 310};
    constexpr int kPatchHalf = 36;   // 36x36 降采样模板（步长 2 -> 覆盖 72x72 原图）
    constexpr int kSearchHalf = 140; // 搜索半径 140px（最大无溢出追踪位移 ±104px）

    std::vector<double> dxs;
    std::vector<double> dys;

    for (int cy : kCentersY) {
        for (int cx : kCentersX) {
            if (cx - kSearchHalf < 0 || cx + kSearchHalf >= after.width() ||
                cy - kSearchHalf < 0 || cy + kSearchHalf >= after.height() ||
                cx - kPatchHalf < 0 || cx + kPatchHalf >= before.width() ||
                cy - kPatchHalf < 0 || cy + kPatchHalf >= before.height()) {
                continue;
            }
            Image patch(kPatchHalf, kPatchHalf, PixelFormat::Gray8);
            double sum = 0.0;
            double sq = 0.0;
            int cursor_px = 0;
            for (int py = 0; py < kPatchHalf; ++py) {
                const std::uint8_t* brow = before.row(cy - kPatchHalf + py * 2);
                std::uint8_t* prow = patch.row(py);
                for (int px = 0; px < kPatchHalf; ++px) {
                    const std::uint8_t* p = brow + (cx - kPatchHalf + px * 2) * cb;
                    const HsvPixel hsv = bgr_to_hsv(p[0], p[1], p[2]);
                    if (is_green_preview_hsv(hsv) || is_red_blocked_hsv(hsv)) {
                        ++cursor_px;
                    }
                    const std::uint8_t luma = static_cast<std::uint8_t>((p[0] + 2 * p[1] + p[2]) >> 2);
                    prow[px] = luma;
                    sum += static_cast<double>(luma);
                    sq += static_cast<double>(luma) * static_cast<double>(luma);
                }
            }
            // 跳过被绿色/红色预览光标污染的子块，防止光标跳变或静止误导地面位移测量
            if (cursor_px > 24) continue;
            const double n = static_cast<double>(kPatchHalf * kPatchHalf);
            const double mean = sum / n;
            const double stddev = std::sqrt(std::max(0.0, sq / n - mean * mean));
            if (stddev < 1.8) continue;

            Image area(kSearchHalf, kSearchHalf, PixelFormat::Gray8);
            for (int ay = 0; ay < kSearchHalf; ++ay) {
                const std::uint8_t* arow_src = after.row(cy - kSearchHalf + ay * 2);
                std::uint8_t* arow = area.row(ay);
                for (int ax = 0; ax < kSearchHalf; ++ax) {
                    const std::uint8_t* p = arow_src + (cx - kSearchHalf + ax * 2) * ca;
                    arow[ax] = static_cast<std::uint8_t>((p[0] + 2 * p[1] + p[2]) >> 2);
                }
            }
            const MatchResult m = match_template_best(area.view(), patch.view(), MatchMethod::CCoeffNormed);
            if (m.valid && m.score >= 0.68) {
                const int zero_loc = (kSearchHalf - kPatchHalf) / 2;
                dxs.push_back(static_cast<double>((m.location.x - zero_loc) * 2));
                dys.push_back(static_cast<double>((m.location.y - zero_loc) * 2));
            }
        }
    }

    std::optional<std::pair<double, double>> sub_cand;
    std::size_t sub_inliers = 0u;
    if (dxs.size() >= 2u) {
        const double med_x = common::median_small(dxs);
        const double med_y = common::median_small(dys);
        std::size_t inliers = 0u;
        for (std::size_t i = 0; i < dxs.size(); ++i) {
            if (std::abs(dxs[i] - med_x) <= 6.0 && std::abs(dys[i] - med_y) <= 6.0) {
                ++inliers;
            }
        }
        if (inliers >= 2u) {
            sub_cand = std::make_pair(med_x, med_y);
            sub_inliers = inliers;
        }
    }

    // 双通道决策：两者一致优先取均值；否则优先高共识子块（>=3 内点）或极高置信大块（>=0.86）
    if (wide_cand.has_value() && sub_cand.has_value()) {
        if (std::abs(wide_cand->first - sub_cand->first) <= 10.0 &&
            std::abs(wide_cand->second - sub_cand->second) <= 10.0) {
            return std::make_pair(0.5 * (wide_cand->first + sub_cand->first),
                                  0.5 * (wide_cand->second + sub_cand->second));
        }
        if (sub_inliers >= 3u) return sub_cand;
        if (wide_score >= 0.86) return wide_cand;
        return sub_cand;
    }
    if (sub_cand.has_value()) return sub_cand;
    if (wide_cand.has_value() && wide_score >= 0.78) return wide_cand;
    return std::nullopt;
}

std::vector<LiveJournalEntry> load_live_execution_journal(const fs::path& journal_path) {
    std::vector<LiveJournalEntry> out;
    const auto raw = read_small_text_file(journal_path);
    if (!raw.has_value()) return out;
    const auto parsed = parse_json(*raw);
    if (!parsed.ok() || !parsed.value.is_object()) return out;
    const auto* entries = parsed.value.find("entries");
    if (entries == nullptr || !entries->is_array()) return out;

    for (const auto& item : entries->as_array()) {
        if (!item.is_object()) continue;
        LiveJournalEntry e{};
        if (const auto* v = item.find("blueprintId"); v && v->is_string()) e.blueprint_id = v->as_string();
        else if (const auto* v2 = item.find("blueprint_id"); v2 && v2->is_string()) e.blueprint_id = v2->as_string();
        if (const auto* v = item.find("revision"); v && v->is_number()) e.revision = v->as_int();
        if (const auto* v = item.find("targetId"); v && v->is_string()) e.target_id = v->as_string();
        else if (const auto* v2 = item.find("target_id"); v2 && v2->is_string()) e.target_id = v2->as_string();
        if (const auto* v = item.find("gx"); v && v->is_number()) e.gx = v->as_int();
        if (const auto* v = item.find("gz"); v && v->is_number()) e.gz = v->as_int();
        if (const auto* v = item.find("state"); v && v->is_string()) e.state = v->as_string();
        if (const auto* v = item.find("materialId"); v && v->is_string()) e.material_id = v->as_string();
        else if (const auto* v2 = item.find("material_id"); v2 && v2->is_string()) e.material_id = v2->as_string();
        if (const auto* v = item.find("updatedAtMs"); v && v->is_number()) e.updated_at_ms = v->as_int64();
        else if (const auto* v2 = item.find("updated_at_ms"); v2 && v2->is_number()) e.updated_at_ms = v2->as_int64();
        if (!e.blueprint_id.empty() && !e.state.empty()) {
            out.push_back(std::move(e));
        }
    }
    return out;
}

bool save_live_execution_journal_atomic(const fs::path& journal_path,
                                        const std::vector<LiveJournalEntry>& entries) {
    if (journal_path.empty()) return false;
    std::error_code ec;
    fs::create_directories(journal_path.parent_path(), ec);
    if (ec) return false;

    JsonValue root = JsonValue::object();
    root.set("schemaVersion", 1);
    JsonValue arr = JsonValue::array();
    for (const auto& e : entries) {
        JsonValue obj = JsonValue::object();
        obj.set("blueprintId", e.blueprint_id);
        obj.set("revision", e.revision);
        obj.set("targetId", e.target_id);
        obj.set("gx", e.gx);
        obj.set("gz", e.gz);
        obj.set("state", e.state);
        if (!e.material_id.empty()) obj.set("materialId", e.material_id);
        obj.set("updatedAtMs", e.updated_at_ms);
        arr.push_back(std::move(obj));
    }
    root.set("entries", std::move(arr));

    const fs::path tmp_path = journal_path.string() + ".tmp";
    {
        std::ofstream ofs(tmp_path, std::ios::binary | std::ios::trunc);
        if (!ofs.is_open()) return false;
        const std::string dump = root.dump() + "\n";
        ofs.write(dump.data(), static_cast<std::streamsize>(dump.size()));
        if (!ofs.good()) return false;
    }
    fs::rename(tmp_path, journal_path, ec);
    if (ec) {
        fs::remove(journal_path, ec);
        ec.clear();
        fs::rename(tmp_path, journal_path, ec);
    }
    return !ec;
}

BlueprintLiveRunResult run_blueprint_live_construction(TaskContext& ctx,
                                                       const BlueprintBuildConfig& cfg,
                                                       const BlueprintBuildResult& b0_result,
                                                       const MobileRoadUiSpec& ui) {
    BlueprintLiveSession session(ctx, cfg, b0_result, ui);
    return session.run();
}

std::string format_blueprint_live_summary_cn(const BlueprintLiveRunResult& r) {
    std::string nav_part;
    if (r.navigated_to_target) {
        nav_part = "，定点导航至(" + std::to_string(r.target_anchor_cell.gx) + "," +
                   std::to_string(r.target_anchor_cell.gz) + ")->实抵(" +
                   std::to_string(r.arrived_world_cell.gx) + "," +
                   std::to_string(r.arrived_world_cell.gz) + ")";
    }
    return "星球蓝图实机自动建设[" + r.stop_code + "]：" + r.message +
           "（计划 " + std::to_string(r.planned_cells) + " 格 / " + std::to_string(r.planned_runs) +
           " 段，山体 " + std::to_string(r.elevation_steps_applied) +
           "，河流 " + std::to_string(r.water_cells_applied) +
           "，已铺 " + std::to_string(r.verified_cells) +
           "，白线印花 " + std::to_string(r.stamped_cells) +
           "，断点跳过 " + std::to_string(r.skipped_journal_cells) +
           "，阻挡 " + std::to_string(r.blocked_cells) +
           "，缺失材质 " + std::to_string(r.missing_material_cells) +
           "，切材 " + std::to_string(r.material_switches) +
           "，移镜 " + std::to_string(r.camera_pans) +
           "，回锚 " + std::to_string(r.grid_phase_resnaps) +
           "，闭环 " + std::to_string(r.mosaic_loop_closures) +
           "，保存 " + std::to_string(r.save_commits) + " 次" + nav_part + "）";
}

} // namespace petit::blueprint
