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
    return p.h >= 32 && p.h <= 85 && p.s >= 85 && p.v >= 155;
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
std::optional<RoadBuildPlan> compile_direct_road_plan_from_pack(const fs::path& overrides_dir,
                                                                std::string_view pack_id) {
    if (overrides_dir.empty() || !is_safe_blueprint_pack_id(pack_id)) {
        return std::nullopt;
    }
    const fs::path pack_file = overrides_dir / "blueprints" / (std::string(pack_id) + ".json");
    const auto raw = read_small_text_file(pack_file);
    if (!raw.has_value()) return std::nullopt;
    const auto parsed = parse_json(*raw);
    if (!parsed.ok() || !parsed.value.is_object()) return std::nullopt;
    const auto& root = parsed.value;

    RoadBuildCompileOptions opts{};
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
                    opts.protected_cells.insert(WorldCell{x0 + dx, z0 + dz});
                }
            }
        }
    };
    collect_rects(root.find("protected"));
    collect_rects(root.find("protectedZones"));
    collect_rects(root.find("protected_zones"));

    const auto* targets = root.find("targets");
    if (targets == nullptr || !targets->is_array()) return std::nullopt;

    std::vector<RoadCellPlanItem> items;
    for (const auto& t : targets->as_array()) {
        if (!t.is_object()) continue;
        const auto* kind_v = t.find("kind");
        if (kind_v != nullptr && kind_v->is_string() && kind_v->as_string() != "terrain") {
            continue;
        }
        const auto* set_v = t.find("set");
        if (set_v == nullptr || !set_v->is_object()) continue;
        const auto* mat_v = set_v->find("materialId");
        if (mat_v == nullptr) mat_v = set_v->find("material_id");
        if (mat_v == nullptr || !mat_v->is_string() || mat_v->as_string().empty()) continue;

        const auto* gx_v = t.find("gx");
        const auto* gz_v = t.find("gz");
        const auto* w_v = t.find("width");
        const auto* h_v = t.find("height");
        if (!gx_v || !gz_v || !w_v || !h_v) continue;
        const int gx0 = gx_v->as_int();
        const int gz0 = gz_v->as_int();
        const int tw = std::clamp(w_v->as_int(), 1, 256);
        const int th = std::clamp(h_v->as_int(), 1, 256);
        const std::string tid = t.find("id") && t.find("id")->is_string() ? t.find("id")->as_string() : "road";
        const int level = (set_v->find("buildLevel") && set_v->find("buildLevel")->is_number())
                              ? set_v->find("buildLevel")->as_int()
                              : 1;
        std::string color_id;
        if (const auto* cv = set_v->find("colorId"); cv && cv->is_string()) color_id = cv->as_string();
        else if (const auto* cv2 = set_v->find("color_id"); cv2 && cv2->is_string()) color_id = cv2->as_string();
        std::string stamp_id;
        if (const auto* sv = set_v->find("stampId"); sv && sv->is_string()) stamp_id = sv->as_string();
        else if (const auto* sv2 = set_v->find("stamp_id"); sv2 && sv2->is_string()) stamp_id = sv2->as_string();

        for (int dx = 0; dx < tw; ++dx) {
            for (int dz = 0; dz < th; ++dz) {
                RoadCellPlanItem item{};
                item.cell = WorldCell{gx0 + dx, gz0 + dz};
                item.build_level = level;
                item.material_id = mat_v->as_string();
                item.color_id = color_id;
                item.stamp_id = stamp_id;
                item.target_id = tid;
                items.push_back(std::move(item));
            }
        }
    }
    if (items.empty()) return std::nullopt;
    return compile_road_build_plan(items, opts);
}

using JournalKey = std::tuple<std::string, int, std::string, int, int>;

JournalKey make_journal_key(const LiveJournalEntry& e) {
    return {e.blueprint_id, e.revision, e.target_id, e.gx, e.gz};
}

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

        // 1. 准备待施工 RoadBuildPlan（优先消费 B0 快照差分计划；无快照时仅在显式允许直铺下编译）。
        RoadBuildPlan plan = b0_.road_plan;
        if (plan.runs.empty() &&
            b0_.snapshot_status == "MISSING_WORLD_SNAPSHOT" &&
            !cfg_.verify_island_match &&
            cfg_.conflict_policy == BlueprintConflictPolicy::SkipUnknownSafeOnly) {
            const fs::path ov_dir = resolve_overrides();
            if (auto direct = compile_direct_road_plan_from_pack(ov_dir, b0_.pack_id); direct.has_value()) {
                plan = std::move(*direct);
                res.warnings.push_back("使用无快照相对视口直铺模式（已严格剔除 KEEP 保护区）");
            }
        }

        if (plan.runs.empty()) {
            res.ok = true;
            res.stop_code = "nothing_to_build";
            res.message = "当前蓝图无可执行的待铺装路面段（可能已全部完成或被安全策略过滤）";
            return res;
        }

        res.planned_runs = plan.runs.size();
        res.planned_cells = plan.planned_cell_count;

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
            if (!run.material_id.empty()) {
                needed_materials.insert(run.material_id);
            }
        }

        // 2.5 计算全蓝图包围盒几何中心（材质无关、版本不变的确定性目标坐标），
        // 并在存在本地缓存岛屿地图时自动执行定点寻路前往该指定世界位置后再进入星球建设。
        int min_gx = std::numeric_limits<int>::max();
        int max_gx = std::numeric_limits<int>::min();
        int min_gz = std::numeric_limits<int>::max();
        int max_gz = std::numeric_limits<int>::min();
        for (const auto& run_item : plan.runs) {
            for (const auto& st : run_item.stamps) {
                for (const auto& wc : st.covered_cells) {
                    min_gx = std::min(min_gx, wc.gx);
                    max_gx = std::max(max_gx, wc.gx);
                    min_gz = std::min(min_gz, wc.gz);
                    max_gz = std::max(max_gz, wc.gz);
                }
            }
        }
        const WorldCell blueprint_center{
            static_cast<int>(std::floor((static_cast<double>(min_gx) + static_cast<double>(max_gx)) * 0.5)),
            static_cast<int>(std::floor((static_cast<double>(min_gz) + static_cast<double>(max_gz)) * 0.5)),
        };
        res.target_anchor_cell = blueprint_center;
        WorldCell anchor_cell = blueprint_center;
        bool navigated_to_world = false;
        if (!navigate_to_world_anchor_if_needed(blueprint_center, anchor_cell, navigated_to_world, res)) {
            return res;
        }

        // 3. 移动端实机视觉门禁：确认处于或能进入「星球建设 -> 路面」模式。
        ctx_.emit_log("【蓝图实机建设】开始 B1/B3 移动端视觉校验与路面模式准备…");
        if (!ensure_road_mode_ready(res)) {
            return res;
        }

        // 4. 确保切到「路面」子页签与「铺设道路」工具，且先置 1 格做网格步距标定。
        if (!ensure_pave_tool_ready(res)) {
            return res;
        }
        if (!switch_brush_size(1, res)) {
            res.stop_code = "brush_calib_failed";
            res.message = "无法切换到 1 格笔刷完成网格标定，已停止施工";
            return res;
        }

        // 5. 动态材质发现（只扫所需材质，零硬编码槽位）。
        if (!discover_required_materials(needed_materials, res)) {
            res.stop_code = "no_unlocked_materials_matched";
            res.message = "底部材质栏未识别到蓝图所需的任何已解锁路砖，请先在蓝图编辑器执行「未解锁自动映射」";
            return res;
        }

        // 6. 视口单格步距与原点标定（绿框包围盒 + flower_grid_near 交叉核验）。
        // 定点寻路到达后进入建设模式时，镜头默认居中于玩家脚下格子 anchor_cell，故主探针取屏幕正中 (640, 270)；
        // 离线单测/未寻路回退时保留历史主探针偏移确保 100% 向后兼容。
        if (!calibrate_viewport(anchor_cell, navigated_to_world, res)) {
            res.stop_code = "viewport_calibration_failed";
            res.message = "未能标定移动端地面网格尺寸（请确保处于开阔可铺地面上方），已安全拦截落砖";
            return res;
        }
        res.calibration_passed = true;
        // 若需要跨视口施工（任一计划格落于当前安全视口外），优先加载或执行左摇杆双向速度/格数标定并落盘复用。
        load_pan_joystick_calib_if_present();
        bool needs_pan_any = false;
        for (const auto& run_item : plan.runs) {
            const Rect sr = calib_.safe_rect_for_brush(ui_.safe_viewport, (run_item.brush_size == 3) ? 3 : 1, 14);
            for (const auto& st : run_item.stamps) {
                if (!rect_contains(sr, calib_.world_to_screen(st.center))) {
                    needs_pan_any = true;
                    break;
                }
            }
            if (needs_pan_any) break;
        }
        if (needs_pan_any && !calib_.pan_joystick_calibrated) {
            calibrate_pan_joystick(res);
        }
        res.calibration = calib_;
        ctx_.emit_log("【蓝图实机建设】移动端 B1/B3 标定通过：单格 " +
                      std::to_string(static_cast<int>(std::lround(calib_.cell_w_px))) + "x" +
                      std::to_string(static_cast<int>(std::lround(calib_.cell_h_px))) + "px，已发现材质 " +
                      std::to_string(slot_cache_.size()) + " 种" +
                      (calib_.pan_joystick_calibrated
                           ? ("，左摇杆 X=" + std::to_string(static_cast<int>(std::lround(calib_.pan_px_per_sec_x))) +
                              "px/s (" + std::to_string(calib_.pan_cells_per_sec_x()).substr(0, 4) + "格/s) Y=" +
                              std::to_string(static_cast<int>(std::lround(calib_.pan_px_per_sec_y))) + "px/s (" +
                              std::to_string(calib_.pan_cells_per_sec_y()).substr(0, 4) + "格/s)")
                           : ""));

        // 7. 逐段执行 RoadBuildPlan（按材质分组、3x3 优先、共线拖拽 + 单格双击，严格遵守会话上限与分批保存）。
        const std::size_t max_cells_this_session =
            (cfg_.max_cells_per_session > 0)
                ? static_cast<std::size_t>(cfg_.max_cells_per_session)
                : (static_cast<std::size_t>(std::max(1, cfg_.batch_limit)) * 9u);
        std::size_t dirty_since_save = 0u;
        bool journal_dirty = false;
        std::vector<const RoadBuildRun*> pending_stamp_runs;

        for (const auto& run : plan.runs) {
            if (ctx_.should_stop()) {
                res.stop_code = "stopped";
                res.message = "收到停止指令，已保存当前已完成批次";
                break;
            }
            if (res.verified_cells >= max_cells_this_session) {
                res.warnings.push_back("已达到本批核验上限（" + std::to_string(max_cells_this_session) + " 格），暂停待下一轮核验");
                break;
            }

            // 检查是否全部已核实于流水
            bool any_pending_in_run = false;
            for (const auto& st : run.stamps) {
                for (const auto& wc : st.covered_cells) {
                    const std::string tid = st.source_target_ids.empty() ? "road" : st.source_target_ids.front();
                    if (verified_keys.count(JournalKey{b0_.blueprint_id, b0_.revision, tid, wc.gx, wc.gz}) == 0u) {
                        any_pending_in_run = true;
                        break;
                    }
                }
                if (any_pending_in_run) break;
            }
            if (!any_pending_in_run) {
                res.skipped_journal_cells += run.cell_count();
                continue;
            }

            // 检查材质是否在该账号解锁并命中缓存
            const auto slot_it = slot_cache_.find(run.material_id);
            if (slot_it == slot_cache_.end()) {
                res.missing_material_cells += run.cell_count();
                if (std::find(res.missing_materials.begin(), res.missing_materials.end(), run.material_id) ==
                    res.missing_materials.end()) {
                    res.missing_materials.push_back(run.material_id);
                }
                continue;
            }

            // 切换目标材质（最小化切材）
            if (active_material_id_ != run.material_id) {
                if (!select_material(slot_it->second, res)) {
                    res.warnings.push_back("切换材质失败，跳过该材质段: " + run.material_id);
                    res.blocked_cells += run.cell_count();
                    continue;
                }
            }

            // 切换目标笔刷尺寸（1 或 3）
            const int brush = (run.brush_size == 3) ? 3 : 1;
            if (active_brush_size_ != brush) {
                if (!switch_brush_size(brush, res)) {
                    res.warnings.push_back("切换笔刷 " + std::to_string(brush) + " 格失败，跳过段 #" +
                                           std::to_string(run.run_index));
                    res.blocked_cells += run.cell_count();
                    continue;
                }
            }

            // 分片执行该连续段（跳过段内已核实的单个落点，并自动将超出安全视口的格平移拉入视口）
            auto stamp_already_verified = [&](const RoadBrushStamp& st) {
                const std::string tid = st.source_target_ids.empty() ? "road" : st.source_target_ids.front();
                for (const auto& wc : st.covered_cells) {
                    if (verified_keys.count(JournalKey{b0_.blueprint_id, b0_.revision, tid, wc.gx, wc.gz}) == 0u) {
                        return false;
                    }
                }
                return !st.covered_cells.empty();
            };

            std::size_t idx = 0u;
            while (idx < run.stamps.size() && !ctx_.should_stop() &&
                   res.verified_cells < max_cells_this_session) {
                if (stamp_already_verified(run.stamps[idx])) {
                    res.skipped_journal_cells += run.stamps[idx].covered_cells.size();
                    ++idx;
                    continue;
                }
                const auto& first_stamp = run.stamps[idx];
                if (!ensure_cell_in_safe_viewport(first_stamp.center, brush, res)) {
                    record_stamp_state(first_stamp, "BLOCKED", journal, verified_keys, journal_dirty);
                    res.blocked_cells += first_stamp.covered_cells.size();
                    ++idx;
                    continue;
                }

                // 尽量把同连续段中全部未核实且落于当前安全视口的相邻 stamp 合并为一次流畅拖拽连铺
                const Rect safe_rect = calib_.safe_rect_for_brush(ui_.safe_viewport, brush, 14);
                std::size_t end_idx = idx;
                while (end_idx + 1u < run.stamps.size()) {
                    if (stamp_already_verified(run.stamps[end_idx + 1u])) break;
                    const Point next_pt = calib_.world_to_screen(run.stamps[end_idx + 1u].center);
                    if (!rect_contains(safe_rect, next_pt)) break;
                    ++end_idx;
                }

                const bool is_multi = (end_idx > idx);
                const Point start_pt = calib_.world_to_screen(run.stamps[idx].center);
                const Point end_pt = calib_.world_to_screen(run.stamps[end_idx].center);

                const bool built = is_multi
                                       ? execute_collinear_drag(start_pt, end_pt, brush, res)
                                       : execute_single_stamp(start_pt, brush, res);

                for (std::size_t k = idx; k <= end_idx; ++k) {
                    const auto& st = run.stamps[k];
                    if (built) {
                        record_stamp_state(st, "VERIFIED", journal, verified_keys, journal_dirty);
                        res.verified_cells += st.covered_cells.size();
                        dirty_since_save += st.covered_cells.size();
                    } else {
                        record_stamp_state(st, "BLOCKED", journal, verified_keys, journal_dirty);
                        res.blocked_cells += st.covered_cells.size();
                    }
                }
                idx = end_idx + 1u;

                // 达到单批上限后立刻点击游戏右侧软盘保存按钮并落盘流水
                if (dirty_since_save >= static_cast<std::size_t>(std::max(1, cfg_.batch_limit))) {
                    if (commit_in_game_save(res)) {
                        dirty_since_save = 0u;
                    }
                    if (journal_dirty) {
                        (void)save_live_execution_journal_atomic(journal_path, journal);
                        journal_dirty = false;
                    }
                }
            }
            if (!run.stamp_id.empty()) {
                pending_stamp_runs.push_back(&run);
            }
        }

        // 7.5 若包含有向白线印花（stamp_id 非空），切入「印花 -> 绿茵场」按 5 基础线型 + 旋转次数精准覆印。
        if (!pending_stamp_runs.empty() && !ctx_.should_stop()) {
            execute_white_line_stamp_runs(pending_stamp_runs, res, dirty_since_save);
        }

        // 收尾：若有未保存落砖则点击右侧软盘保存按钮，并原子持久化 execution_journal.json
        if (dirty_since_save > 0u) {
            (void)commit_in_game_save(res);
        }
        if (journal_dirty) {
            (void)save_live_execution_journal_atomic(journal_path, journal);
        }
        res.calibration = calib_;

        const fs::path anchor_cache_path = resolve_overrides() / "blueprints" / "live_viewport_anchor.json";
        if (res.stop_code.empty()) {
            res.ok = (res.verified_cells > 0u || res.skipped_journal_cells == res.planned_cells);
            res.stop_code = res.ok ? "live_batch_completed" : "live_batch_no_progress";
            res.message = res.ok
                              ? ("移动端自动建设本批完成：已铺设核验 " + std::to_string(res.verified_cells) +
                                 " 格，断点跳过 " + std::to_string(res.skipped_journal_cells) +
                                 " 格，障碍/阻挡 " + std::to_string(res.blocked_cells) + " 格")
                              : "未产生任何有效落砖（目标均被障碍阻挡或材质未解锁）";
            // 若本次经定点导航或已复用定点锚点完成铺装且仍停留在建设视口内，记录当前屏幕中心 (640, 270)
            // 对应的精确世界格，供紧随其后的同地一键换材重铺/断点续铺零抖动复用（目标移远或离场则自动失效重走 M 图寻路）。
            if (res.ok && (navigated_to_world || reused_viewport_anchor_) && calib_.calibrated) {
                const double dx_cells = (640.0 - calib_.anchor_px_x) / std::max(10.0, calib_.cell_w_px);
                const double dy_cells = (270.0 - calib_.anchor_px_y) / std::max(10.0, calib_.cell_h_px);
                const WorldCell final_center_wc{
                    calib_.anchor_cell.gx + static_cast<int>(std::lround(dx_cells)),
                    calib_.anchor_cell.gz - static_cast<int>(std::lround(dy_cells)),
                };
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

        // 若当前仍停留在「星球建设 -> 路面」界面，且最近 15 分钟内刚在本岛同一视口中心（<=3.5 格）完成定点定位，
        // 直接复用既有亚像素镜头锚点，避免无谓退回主世界在无特征雪原重开 M 图引发 ±1 行漂移。
        const fs::path anchor_cache_path = resolve_overrides() / "blueprints" / "live_viewport_anchor.json";
        if (const auto cached_anchor = load_viewport_anchor_cache(anchor_cache_path); cached_anchor.has_value()) {
            const std::int64_t age_ms = std::abs(now_epoch_ms() - cached_anchor->updated_at_ms);
            const bool island_ok = cfg_.island_id.empty() || cached_anchor->island_id.empty() ||
                                   cfg_.island_id == cached_anchor->island_id;
            const double dist = std::hypot(
                static_cast<double>(cached_anchor->center_cell.gx - target_center.gx),
                static_cast<double>(cached_anchor->center_cell.gz - target_center.gz));
            if (island_ok && age_ms <= 15LL * 60LL * 1000LL && dist <= 3.5) {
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
        if (!ctx_.touch->click(p.x, p.y)) return false;
        sleep_s(post_delay_s);
        return true;
    }

    bool swipe_ref(Point from_ref, Point to_ref, int duration_ms, double post_delay_s = 0.30) {
        if (ctx_.should_stop() || ctx_.touch == nullptr) return false;
        const Point p1 = to_phys(from_ref);
        const Point p2 = to_phys(to_ref);
        if (!ctx_.touch->swipe(p1.x, p1.y, p2.x, p2.y, duration_ms, 0)) return false;
        sleep_s(post_delay_s);
        return true;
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
        const int mid_x = ui_.safe_viewport.x + ui_.safe_viewport.w / 2;
        const int mid_y = ui_.safe_viewport.y + ui_.safe_viewport.h / 2;
        // 定点寻路进建设模式时，3D 俯视镜头以玩家站位格为画面正中 (640, 270)；
        // 离线单测或相对模式保持历史 (mid_x - 80, mid_y) = (590, 270) 以完全兼容既有夹具。
        const std::vector<Point> probe_candidates = center_camera_probe
            ? std::vector<Point>{
                  Point{640, mid_y},
                  Point{560, mid_y},
                  Point{720, mid_y},
                  Point{640, mid_y - 45},
              }
            : std::vector<Point>{
                  Point{mid_x - 80, mid_y},
                  Point{mid_x - 160, mid_y - 10},
                  Point{mid_x + 40, mid_y + 10},
                  Point{mid_x - 60, mid_y + 55},
              };

        for (const Point& probe_pt : probe_candidates) {
            if (!rect_contains(ui_.safe_viewport, probe_pt)) continue;

            // 防误落砖守卫：进入「路面」时游戏默认已在屏幕中心 (640, 270) 显示 1x1 绿色预览框；
            // 若该探针点上已存在绿框，严禁再次单击（否则等同二次点击落砖，会误铺 1 格杂砖！），直接零触控读取包围盒标定。
            auto frame = capture_norm();
            if (!frame) return false;
            PreviewProbeResult box = probe_road_preview_box(frame->view(), probe_pt, 55, 45);
            if (!box.found && !box.blocked) {
                // 该点当前无预览框 -> 单击仅移动绿色预览光标，绝不落砖
                if (!tap_ref(probe_pt, 0.30)) return false;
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
                        // 双通道加权融合（绿框主锚定 + 地面网格稳态平滑）
                        cw = 0.65 * cw + 0.35 * gw;
                        ch = 0.65 * ch + 0.35 * gh;
                    }
                }
            }
            if (cw >= 32.0 && ch >= 24.0) {
                calib_.calibrated = true;
                calib_.anchor_cell = anchor_cell;
                calib_.anchor_px_x = static_cast<double>(center.x);
                calib_.anchor_px_y = static_cast<double>(center.y);
                calib_.cell_w_px = cw;
                calib_.cell_h_px = ch;
                return true;
            }
        }
        return false;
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
            if (!ctx_.touch->down(0, p0.x, p0.y, 1)) return false;
            sleep_s(0.035);
            if (!ctx_.touch->move(0, p1.x, p1.y, 1)) {
                (void)ctx_.touch->up(0);
                return false;
            }
            sleep_s(static_cast<double>(clamped_ms) / 1000.0);
            (void)ctx_.touch->up(0);
            sleep_s(0.24);
            return true;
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
        if (const auto* vx = obj.find("panPxPerSecX"); vx && vx->is_number() && vx->as_double() >= 45.0) {
            calib_.pan_px_per_sec_x = std::clamp(vx->as_double(), 45.0, 900.0);
        } else {
            return;
        }
        if (const auto* vy = obj.find("panPxPerSecY"); vy && vy->is_number() && vy->as_double() >= 40.0) {
            calib_.pan_px_per_sec_y = std::clamp(vy->as_double(), 40.0, 900.0);
        } else {
            return;
        }
        if (const auto* dt = obj.find("panDeadtimeS"); dt && dt->is_number()) {
            calib_.pan_deadtime_s = std::clamp(dt->as_double(), 0.0, 0.25);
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
        obj.set("schemaVersion", 1);
        obj.set("panPxPerSecX", calib_.pan_px_per_sec_x);
        obj.set("panPxPerSecY", calib_.pan_px_per_sec_y);
        obj.set("panCellsPerSecX", calib_.pan_cells_per_sec_x());
        obj.set("panCellsPerSecY", calib_.pan_cells_per_sec_y());
        obj.set("panDeadtimeS", calib_.pan_deadtime_s);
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

    // 开局双向微推标定左摇杆精确速度 (px/s 与 格/s) 并回正镜头，避免纯靠硬编码速度估算导致多视口漂移。
    void calibrate_pan_joystick(BlueprintLiveRunResult& res) {
        if (ctx_.should_stop()) return;
        // 标定前先把绿色预览框移到视口边缘停泊，彻底避免高亮度绿框污染中央地面位移匹配
        (void)tap_ref(ui_.neutral_park_pt, 0.20);
        constexpr int kProbeMs = 300;
        const double eff_s = std::max(0.10, (static_cast<double>(kProbeMs) / 1000.0) - calib_.pan_deadtime_s);

        auto measure_axis = [&](double ux, double uy) -> std::optional<double> {
            double total_dist = 0.0;
            int valid_cnt = 0;
            const std::array<double, 2> signs = {1.0, -1.0};
            for (double sgn : signs) {
                auto f0 = capture_norm();
                if (!f0) return std::nullopt;
                if (!hold_pan_joystick(ux * sgn, uy * sgn, kProbeMs)) return std::nullopt;
                ++res.camera_pans;
                res.zero_touch_guaranteed = false;
                auto f1 = capture_norm();
                if (!f1) return std::nullopt;
                if (const auto m = measure_camera_shift_px(f0->view(), f1->view()); m.has_value()) {
                    const double proj = -(m->first * ux * sgn + m->second * uy * sgn);
                    if (proj >= 10.0 && proj <= 260.0) {
                        calib_.anchor_px_x += m->first;
                        calib_.anchor_px_y += m->second;
                        total_dist += proj;
                        ++valid_cnt;
                    }
                }
            }
            if (valid_cnt == 0) return std::nullopt;
            return (total_dist / static_cast<double>(valid_cnt)) / eff_s;
        };

        const auto vx = measure_axis(1.0, 0.0);
        const auto vy = measure_axis(0.0, 1.0);
        if (vx.has_value()) {
            calib_.pan_px_per_sec_x = std::clamp(*vx, 45.0, 900.0);
        }
        if (vy.has_value()) {
            calib_.pan_px_per_sec_y = std::clamp(*vy, 40.0, 900.0);
        }
        if (vx.has_value() || vy.has_value()) {
            calib_.pan_joystick_calibrated = true;
            save_pan_joystick_calib();
            resnap_grid_phase_after_pan(res);
        }
    }

    // 移镜后零误差核心：任选当前安全视口中心附近一格世界坐标，单击移动绿框读取游戏真实对齐格心，
    // 若残差在半格内（<=0.42 格）直接把亚像素累计误差清零至 0.00 px，保证连移数十次镜头零错格！
    void resnap_grid_phase_after_pan(BlueprintLiveRunResult& res) {
        if (!calib_.calibrated || ctx_.should_stop()) return;
        const int target_x = ui_.safe_viewport.x + ui_.safe_viewport.w / 2;
        const int target_y = ui_.safe_viewport.y + ui_.safe_viewport.h / 2;
        const int dx_cells = static_cast<int>(std::lround((static_cast<double>(target_x) - calib_.anchor_px_x) /
                                                          std::max(10.0, calib_.cell_w_px)));
        const int dy_cells = static_cast<int>(std::lround((static_cast<double>(target_y) - calib_.anchor_px_y) /
                                                          std::max(10.0, calib_.cell_h_px)));
        const WorldCell ref_cell{calib_.anchor_cell.gx + dx_cells, calib_.anchor_cell.gz - dy_cells};
        const Point pred_pt = calib_.world_to_screen(ref_cell);
        if (!rect_contains(ui_.safe_viewport, pred_pt)) return;

        auto frame = capture_norm();
        if (!frame) return;
        PreviewProbeResult box = probe_road_preview_box(frame->view(), pred_pt, 46, 38);
        if (!box.found && !box.blocked) {
            if (!tap_ref(pred_pt, 0.22)) return;
            res.zero_touch_guaranteed = false;
            frame = capture_norm();
            if (!frame) return;
            box = probe_road_preview_box(frame->view(), pred_pt, 56, 46);
        }
        if (!box.found || box.blocked) return;
        const double rx = static_cast<double>(box.center.x - pred_pt.x);
        const double ry = static_cast<double>(box.center.y - pred_pt.y);
        if (std::abs(rx) <= 0.42 * calib_.cell_w_px && std::abs(ry) <= 0.42 * calib_.cell_h_px) {
            calib_.anchor_px_x += rx;
            calib_.anchor_px_y += ry;
            ++res.grid_phase_resnaps;
        }
        (void)tap_ref(choose_safe_park_point(pred_pt), 0.18);
    }

    Point choose_safe_park_point(Point avoid_pt) {
        const double d1 = std::hypot(static_cast<double>(ui_.neutral_park_pt.x - avoid_pt.x),
                                     static_cast<double>(ui_.neutral_park_pt.y - avoid_pt.y));
        const double d2 = std::hypot(static_cast<double>(ui_.neutral_park_alt_pt.x - avoid_pt.x),
                                     static_cast<double>(ui_.neutral_park_alt_pt.y - avoid_pt.y));
        Point chosen = (d1 >= d2) ? ui_.neutral_park_pt : ui_.neutral_park_alt_pt;
        if (last_park_pt_.has_value() && chosen.x == last_park_pt_->x && chosen.y == last_park_pt_->y) {
            const Point other = (chosen.x == ui_.neutral_park_pt.x && chosen.y == ui_.neutral_park_pt.y)
                                    ? ui_.neutral_park_alt_pt
                                    : ui_.neutral_park_pt;
            const double d_other = std::hypot(static_cast<double>(other.x - avoid_pt.x),
                                              static_cast<double>(other.y - avoid_pt.y));
            if (d_other >= std::max(calib_.cell_w_px * 1.8, 120.0)) {
                chosen = other;
            }
        }
        last_park_pt_ = chosen;
        return chosen;
    }

    bool ensure_cell_in_safe_viewport(WorldCell cell, int brush_size, BlueprintLiveRunResult& res) {
        const Rect safe = calib_.safe_rect_for_brush(ui_.safe_viewport, brush_size, 14);
        if (rect_contains(safe, calib_.world_to_screen(cell))) {
            return true;
        }
        const double target_cx = static_cast<double>(safe.x) + safe.w * 0.5;
        const double target_cy = static_cast<double>(safe.y) + safe.h * 0.5;
        bool did_pan = false;

        for (int iter = 0; iter < 16 && !ctx_.should_stop(); ++iter) {
            const Point cur_pt = calib_.world_to_screen(cell);
            if (rect_contains(safe, cur_pt)) break;

            const double want_cam_dx = static_cast<double>(cur_pt.x) - target_cx;
            const double want_cam_dy = static_cast<double>(cur_pt.y) - target_cy;
            const double dist = std::hypot(want_cam_dx, want_cam_dy);
            if (dist < 10.0) break;

            const double ux = want_cam_dx / dist;
            const double uy = want_cam_dy / dist;
            const double speed = std::max(45.0, std::hypot(ux * calib_.pan_px_per_sec_x, uy * calib_.pan_px_per_sec_y));
            // 单步控制 <=84px（严格小于子块匹配 ±104px 上限，杜绝大跨度丢锁）
            const double step_px = std::min(dist, 84.0);
            const int hold_ms = std::clamp(
                static_cast<int>(std::lround(((step_px / speed) + calib_.pan_deadtime_s) * 1000.0)), 110, 720);

            auto before = capture_norm();
            if (!before) return false;
            if (!hold_pan_joystick(ux, uy, hold_ms)) return false;
            ++res.camera_pans;
            did_pan = true;
            auto after = capture_norm();
            if (!after) return false;

            const auto measured = measure_camera_shift_px(before->view(), after->view());
            const double eff_sec = std::max(0.06, (static_cast<double>(hold_ms) / 1000.0) - calib_.pan_deadtime_s);
            const double expected_dx = -ux * calib_.pan_px_per_sec_x * eff_sec;
            const double expected_dy = -uy * calib_.pan_px_per_sec_y * eff_sec;
            const double expected_mag = std::hypot(expected_dx, expected_dy);
            bool accept_measured = false;
            if (measured.has_value()) {
                const double dot = measured->first * expected_dx + measured->second * expected_dy;
                const double meas_mag = std::hypot(measured->first, measured->second);
                const bool basic_ok =
                    (dot > 0.0 && meas_mag >= 0.25 * expected_mag && meas_mag <= 2.8 * std::max(36.0, expected_mag));
                if (basic_ok) {
                    if (calib_.pan_joystick_calibrated) {
                        // 反周期混叠门控：左摇杆速度已标定时，拒绝偏离预测值超过 0.38 格的互相关峰，
                        // 从数学上杜绝拼豆/棋盘格等周期性已铺地砖引发 ±1 格跳周期漂移！
                        const double err_x = std::abs(measured->first - expected_dx);
                        const double err_y = std::abs(measured->second - expected_dy);
                        if (err_x <= 0.38 * calib_.cell_w_px && err_y <= 0.38 * calib_.cell_h_px) {
                            accept_measured = true;
                        }
                    } else {
                        accept_measured = true;
                    }
                }
            }
            if (accept_measured) {
                calib_.anchor_px_x += measured->first;
                calib_.anchor_px_y += measured->second;
                if (eff_sec > 0.10) {
                    bool updated_v = false;
                    if (std::abs(ux) > 0.45 && std::abs(measured->first) > 12.0) {
                        const double obs_vx = std::abs(measured->first) / (eff_sec * std::abs(ux));
                        calib_.pan_px_per_sec_x = std::clamp(0.55 * calib_.pan_px_per_sec_x + 0.45 * obs_vx, 45.0, 900.0);
                        updated_v = true;
                    }
                    if (std::abs(uy) > 0.45 && std::abs(measured->second) > 12.0) {
                        const double obs_vy = std::abs(measured->second) / (eff_sec * std::abs(uy));
                        calib_.pan_px_per_sec_y = std::clamp(0.55 * calib_.pan_px_per_sec_y + 0.45 * obs_vy, 40.0, 900.0);
                        updated_v = true;
                    }
                    if (updated_v) {
                        calib_.pan_joystick_calibrated = true;
                        save_pan_joystick_calib();
                    }
                }
            } else {
                calib_.anchor_px_x += expected_dx;
                calib_.anchor_px_y += expected_dy;
            }
        }
        if (did_pan) {
            resnap_grid_phase_after_pan(res);
        }
        return rect_contains(safe, calib_.world_to_screen(cell));
    }

    bool execute_single_stamp(Point pt, int brush_size, BlueprintLiveRunResult& res) {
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
            (probe.found || probe.blocked) &&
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
        const bool snapped_on_target =
            probe.found &&
            std::abs(probe.center.x - pt.x) <= static_cast<int>(std::lround(calib_.cell_w_px * 0.45)) &&
            std::abs(probe.center.y - pt.y) <= static_cast<int>(std::lround(calib_.cell_h_px * 0.45));
        const Point commit_pt = snapped_on_target ? probe.center : pt;

        // 第 2 步：二次点击绿框中心（已通过 MuMu 实机证实可精准落单格 / 3x3 块）
        if (!tap_ref(commit_pt, 0.30)) return false;

        // 第 3 步：移开绿色画笔光标至动态远离位再对比足迹 MAD 与右侧撤销/保存点亮回执（绝不连点同一停泊格）
        const Point park_pt = choose_safe_park_point(commit_pt);
        (void)tap_ref(park_pt, 0.22);
        auto after = capture_norm();
        if (!after) return false;

        const int half_w = std::max(12, static_cast<int>(std::lround(calib_.cell_w_px * 0.45 * brush_size)));
        const int half_h = std::max(10, static_cast<int>(std::lround(calib_.cell_h_px * 0.45 * brush_size)));
        const Rect footprint{commit_pt.x - half_w, commit_pt.y - half_h, half_w * 2, half_h * 2};
        double mad = compute_patch_mad(before->view(), after->view(), footprint);
        bool save_now_lit = is_right_action_button_lit(after->view(), ui_.save_btn, ui_.right_btn_radius);
        bool undo_now_lit = is_right_action_button_lit(after->view(), ui_.undo_btn, ui_.right_btn_radius);

        if (mad >= 2.2 || (!save_was_lit && (save_now_lit || undo_now_lit))) {
            return true;
        }
        if (probe.found) {
            if (!tap_ref(commit_pt, 0.25)) return false;
            if (!tap_ref(commit_pt, 0.28)) return false;
            (void)tap_ref(choose_safe_park_point(commit_pt), 0.22);
            auto retry_after = capture_norm();
            if (!retry_after) return false;
            mad = compute_patch_mad(before->view(), retry_after->view(), footprint);
            save_now_lit = is_right_action_button_lit(retry_after->view(), ui_.save_btn, ui_.right_btn_radius);
            undo_now_lit = is_right_action_button_lit(retry_after->view(), ui_.undo_btn, ui_.right_btn_radius);
            if (mad >= 2.2 || (!save_was_lit && (save_now_lit || undo_now_lit))) {
                return true;
            }
            const double cursor_cleared_mad = compute_patch_mad(probe_frame->view(), retry_after->view(), footprint);
            if (cursor_cleared_mad >= 5.0) {
                return true;
            }
        }
        return false;
    }

    void execute_white_line_stamp_runs(const std::vector<const RoadBuildRun*>& stamp_runs,
                                       BlueprintLiveRunResult& res,
                                       std::size_t& dirty_since_save) {
        if (stamp_runs.empty() || ctx_.should_stop()) return;
        ctx_.emit_log("【蓝图实机建设】开始切换「印花 -> 绿茵场」覆印 " +
                      std::to_string(stamp_runs.size()) + " 段有向白线印花…");
        if (!tap_ref(ui_.subtab_stamp_btn, 0.45)) return;
        if (!tap_ref(ui_.stamp_greenfield_card_btn, 0.45)) {
            (void)tap_ref(ui_.subtab_road_btn, 0.30);
            return;
        }
        int active_slot = -1;
        int active_rot = 0;

        for (const RoadBuildRun* run : stamp_runs) {
            if (ctx_.should_stop()) break;
            const auto mapping = resolve_white_line_stamp_slot(run->stamp_id);
            if (!mapping.has_value()) {
                res.warnings.push_back("未识别的白线印花类型，跳过: " + run->stamp_id);
                continue;
            }
            if (active_slot != mapping->slot_index) {
                const Point slot_pt{
                    static_cast<int>(std::lround(ui_.stamp_slot_first_x + mapping->slot_index * ui_.stamp_slot_step_x)),
                    ui_.stamp_slot_y,
                };
                if (!tap_ref(slot_pt, 0.30)) break;
                active_slot = mapping->slot_index;
                active_rot = 0;
            }
            const int delta_rot = (mapping->rotations - active_rot + 4) % 4;
            for (int r = 0; r < delta_rot && !ctx_.should_stop(); ++r) {
                (void)tap_ref(ui_.stamp_rotate_btn, 0.25);
            }
            active_rot = mapping->rotations;

            for (const auto& st : run->stamps) {
                if (ctx_.should_stop()) break;
                if (!ensure_cell_in_safe_viewport(st.center, 1, res)) continue;
                const Point pt = calib_.world_to_screen(st.center);
                if (execute_single_stamp(pt, 1, res)) {
                    ++res.stamped_cells;
                    ++dirty_since_save;
                }
                if (dirty_since_save >= static_cast<std::size_t>(std::max(1, cfg_.batch_limit))) {
                    if (commit_in_game_save(res)) {
                        dirty_since_save = 0u;
                    }
                }
            }
        }
        (void)tap_ref(ui_.subtab_road_btn, 0.35);
    }

    bool execute_collinear_drag(Point start_pt, Point end_pt, int brush_size, BlueprintLiveRunResult& res) {
        auto before = capture_norm();
        if (!before) return false;
        const bool save_was_lit = is_right_action_button_lit(before->view(), ui_.save_btn, ui_.right_btn_radius);

        // 先单击起点探测非阻挡（零落砖风险）
        if (!tap_ref(start_pt, 0.22)) return false;
        res.zero_touch_guaranteed = false;
        auto probe_frame = capture_norm();
        if (!probe_frame) return false;
        const PreviewProbeResult probe = probe_road_preview_box(
            probe_frame->view(), start_pt,
            static_cast<int>(std::lround(calib_.cell_w_px * (brush_size == 3 ? 2.0 : 1.3))),
            static_cast<int>(std::lround(calib_.cell_h_px * (brush_size == 3 ? 2.0 : 1.3))));
        if (probe.blocked) {
            return false;
        }
        const Point drag_start = probe.found ? probe.center : start_pt;
        const double dist_px = std::hypot(static_cast<double>(end_pt.x - drag_start.x),
                                          static_cast<double>(end_pt.y - drag_start.y));
        const int duration_ms = std::clamp(static_cast<int>(std::lround(dist_px * 3.8 + 260.0)), 420, 1800);
        if (!swipe_ref(drag_start, end_pt, duration_ms, 0.32)) return false;

        // 移开绿色画笔光标校验起止区足迹 MAD + 保存钮点亮回执
        (void)tap_ref(ui_.neutral_park_pt, 0.22);
        auto after = capture_norm();
        if (!after) return false;

        const int half_w = std::max(14, static_cast<int>(std::lround(calib_.cell_w_px * 0.45 * brush_size)));
        const int half_h = std::max(12, static_cast<int>(std::lround(calib_.cell_h_px * 0.45 * brush_size)));
        const Rect start_fp{drag_start.x - half_w, drag_start.y - half_h, half_w * 2, half_h * 2};
        const Rect end_fp{end_pt.x - half_w, end_pt.y - half_h, half_w * 2, half_h * 2};
        double mad_start = compute_patch_mad(before->view(), after->view(), start_fp);
        double mad_end = compute_patch_mad(before->view(), after->view(), end_fp);
        bool save_now_lit = is_right_action_button_lit(after->view(), ui_.save_btn, ui_.right_btn_radius);
        bool undo_now_lit = is_right_action_button_lit(after->view(), ui_.undo_btn, ui_.right_btn_radius);

        if (std::max(mad_start, mad_end) >= 2.2 || (!save_was_lit && (save_now_lit || undo_now_lit))) {
            return true;
        }
        // 同材质整段幂等覆铺保护：先重试 1 次拖拽；若起止像素未变但绿框移开帧差显著，确认地面已匹配目标材质
        if (probe.found) {
            if (!swipe_ref(drag_start, end_pt, duration_ms, 0.32)) return false;
            (void)tap_ref(ui_.neutral_park_pt, 0.22);
            auto retry_after = capture_norm();
            if (!retry_after) return false;
            mad_start = compute_patch_mad(before->view(), retry_after->view(), start_fp);
            mad_end = compute_patch_mad(before->view(), retry_after->view(), end_fp);
            save_now_lit = is_right_action_button_lit(retry_after->view(), ui_.save_btn, ui_.right_btn_radius);
            undo_now_lit = is_right_action_button_lit(retry_after->view(), ui_.undo_btn, ui_.right_btn_radius);
            if (std::max(mad_start, mad_end) >= 2.2 || (!save_was_lit && (save_now_lit || undo_now_lit))) {
                return true;
            }
            const double cursor_cleared_mad = compute_patch_mad(probe_frame->view(), retry_after->view(), start_fp);
            if (cursor_cleared_mad >= 5.0) {
                return true;
            }
        }
        return false;
    }

    bool commit_in_game_save(BlueprintLiveRunResult& res) {
        auto frame = capture_norm();
        if (!frame) return false;
        if (!is_right_action_button_lit(frame->view(), ui_.save_btn, ui_.right_btn_radius)) {
            return false;
        }
        if (!tap_ref(ui_.save_btn, 0.45)) return false;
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
    int active_brush_size_ = 0;
    int current_material_page_ = 0;
    bool reused_viewport_anchor_ = false;
    std::string active_island_id_;
    std::optional<Point> last_park_pt_;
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

Point RoadViewportCalibration::world_to_screen(WorldCell cell) const noexcept {
    // world-cell-v1：gx 向东递增 (+x)，gz 向北递增 (屏幕向上即 -y)。
    const double dx = static_cast<double>(cell.gx - anchor_cell.gx) * cell_w_px;
    const double dy = -static_cast<double>(cell.gz - anchor_cell.gz) * cell_h_px;
    return Point{
        static_cast<int>(std::lround(anchor_px_x + dx)),
        static_cast<int>(std::lround(anchor_px_y + dy)),
    };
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
    int gmin_x = x1, gmax_x = x0, gmin_y = y1, gmax_y = y0;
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
        for (int x = x0; x <= x1; ++x) {
            const std::uint8_t* px = row + x * ch;
            const HsvPixel hsv = bgr_to_hsv(px[0], px[1], px[2]);
            if (is_green_preview_hsv(hsv)) {
                ++out.green_pixels;
                if (x < gmin_x) gmin_x = x;
                if (x > gmax_x) gmax_x = x;
                if (y < gmin_y) gmin_y = y;
                if (y > gmax_y) gmax_y = y;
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
    if (out.green_pixels >= 180 && gmax_x > gmin_x && gmax_y > gmin_y) {
        out.found = true;
        out.blocked = false;
        out.bbox = Rect{gmin_x, gmin_y, gmax_x - gmin_x + 1, gmax_y - gmin_y + 1};
        out.center = Point{(gmin_x + gmax_x) / 2, (gmin_y + gmax_y) / 2};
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

std::optional<std::pair<double, double>> measure_camera_shift_px(const ImageView& before,
                                                                 const ImageView& after) {
    if (before.empty() || after.empty() || before.channels() < 3 || after.channels() < 3) return std::nullopt;
    if (before.width() < 800 || before.height() < 500 || after.width() < 800 || after.height() < 500) {
        return std::nullopt;
    }

    // 避开顶栏 (y<115)、底栏材质条 (y>435)、左摇杆 (x<215)、右侧按钮列 (x>1120)
    static constexpr std::array<int, 3> kCentersX = {400, 630, 860};
    static constexpr std::array<int, 2> kCentersY = {245, 310};
    constexpr int kPatchHalf = 36;   // 36x36 降采样模板（步长 2 -> 覆盖 72x72 原图）
    constexpr int kSearchHalf = 140; // 搜索半径 140px（最大无溢出追踪位移 ±104px）

    std::vector<double> dxs;
    std::vector<double> dys;
    const int cb = before.channels();
    const int ca = after.channels();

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
            return std::make_pair(med_x, med_y);
        }
    }

    // 宽幅全视口粗配准兜底（降采样 4x，支持 ±160px 大跨度移镜且在纯白淡花影雪地上依然稳健锁定）
    constexpr int kScale = 4;
    constexpr int kTplX0 = 380;
    constexpr int kTplY0 = 190;
    constexpr int kTplW = 480;
    constexpr int kTplH = 140;
    constexpr int kMargin = 160;
    const int ax0 = std::max(0, kTplX0 - kMargin);
    const int ay0 = std::max(0, kTplY0 - kMargin);
    const int ax1 = std::min(after.width(), kTplX0 + kTplW + kMargin);
    const int ay1 = std::min(after.height(), kTplY0 + kTplH + kMargin);
    const int tw = kTplW / kScale;
    const int th = kTplH / kScale;
    const int aw = (ax1 - ax0) / kScale;
    const int ah = (ay1 - ay0) / kScale;
    if (tw < 16 || th < 12 || aw <= tw || ah <= th ||
        kTplX0 + kTplW > before.width() || kTplY0 + kTplH > before.height()) {
        return std::nullopt;
    }
    Image tpl(tw, th, PixelFormat::Gray8);
    double tsum = 0.0, tsq = 0.0;
    for (int y = 0; y < th; ++y) {
        const std::uint8_t* src = before.row(kTplY0 + y * kScale);
        std::uint8_t* dst = tpl.row(y);
        for (int x = 0; x < tw; ++x) {
            const std::uint8_t* p = src + (kTplX0 + x * kScale) * cb;
            const std::uint8_t v = static_cast<std::uint8_t>((p[0] + 2 * p[1] + p[2]) >> 2);
            dst[x] = v;
            tsum += v;
            tsq += static_cast<double>(v) * static_cast<double>(v);
        }
    }
    const double tn = static_cast<double>(tw * th);
    if (std::sqrt(std::max(0.0, tsq / tn - (tsum / tn) * (tsum / tn))) < 1.2) {
        return std::nullopt;
    }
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
    if (wm.valid && wm.score >= 0.65) {
        const double dx = static_cast<double>(ax0 + wm.location.x * kScale - kTplX0);
        const double dy = static_cast<double>(ay0 + wm.location.y * kScale - kTplY0);
        return std::make_pair(dx, dy);
    }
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
           " 段，已铺 " + std::to_string(r.verified_cells) +
           "，断点跳过 " + std::to_string(r.skipped_journal_cells) +
           "，阻挡 " + std::to_string(r.blocked_cells) +
           "，缺失材质 " + std::to_string(r.missing_material_cells) +
           "，切材 " + std::to_string(r.material_switches) +
           "，保存 " + std::to_string(r.save_commits) + " 次" + nav_part + "）";
}

} // namespace petit::blueprint
