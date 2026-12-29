#include "petit/blueprint/blueprint_live_runner.hpp"

#include <cmath>
#include <cstdlib>
#include <filesystem>
#include <fstream>
#include <iostream>
#include <map>
#include <set>
#include <string>
#include <vector>

namespace {

namespace fs = std::filesystem;
namespace bp = petit::blueprint;

int g_failures = 0;

#define CHECK(expr)                                                                            \
    do {                                                                                       \
        if (!(expr)) {                                                                         \
            std::cerr << "[FAIL] " << __FILE__ << ":" << __LINE__ << " CHECK(" #expr ")\n";   \
            ++g_failures;                                                                      \
        }                                                                                      \
    } while (0)

struct ScopedTempDir {
    fs::path path;
    explicit ScopedTempDir(const std::string& tag) {
        path = fs::temp_directory_path() / ("petit_bp_live_" + tag + "_" + std::to_string(std::rand()));
        std::error_code ec;
        fs::remove_all(path, ec);
        fs::create_directories(path, ec);
    }
    ~ScopedTempDir() {
        std::error_code ec;
        fs::remove_all(path, ec);
    }
};

bool rect_contains(const petit::Rect& r, petit::Point pt) noexcept {
    return pt.x >= r.x && pt.x < (r.x + r.w) && pt.y >= r.y && pt.y < (r.y + r.h);
}

void fill_rect_bgr(petit::Image& img, const petit::Rect& r, std::uint8_t b, std::uint8_t g, std::uint8_t red) {
    const petit::Rect c = r.clamped(img.width(), img.height());
    for (int y = c.y; y < c.y + c.h; ++y) {
        std::uint8_t* row = img.row(y);
        for (int x = c.x; x < c.x + c.w; ++x) {
            row[x * 3 + 0] = b;
            row[x * 3 + 1] = g;
            row[x * 3 + 2] = red;
        }
    }
}

void draw_border_bgr(petit::Image& img,
                     const petit::Rect& r,
                     int thickness,
                     std::uint8_t b,
                     std::uint8_t g,
                     std::uint8_t red) {
    fill_rect_bgr(img, {r.x, r.y, r.w, thickness}, b, g, red);
    fill_rect_bgr(img, {r.x, r.y + r.h - thickness, r.w, thickness}, b, g, red);
    fill_rect_bgr(img, {r.x, r.y, thickness, r.h}, b, g, red);
    fill_rect_bgr(img, {r.x + r.w - thickness, r.y, thickness, r.h}, b, g, red);
}

void fill_circle_bgr(petit::Image& img,
                     petit::Point center,
                     int radius,
                     std::uint8_t b,
                     std::uint8_t g,
                     std::uint8_t red) {
    const int r2 = radius * radius;
    for (int y = std::max(0, center.y - radius); y <= std::min(img.height() - 1, center.y + radius); ++y) {
        std::uint8_t* row = img.row(y);
        for (int x = std::max(0, center.x - radius); x <= std::min(img.width() - 1, center.x + radius); ++x) {
            const int dx = x - center.x;
            const int dy = y - center.y;
            if (dx * dx + dy * dy <= r2) {
                row[x * 3 + 0] = b;
                row[x * 3 + 1] = g;
                row[x * 3 + 2] = red;
            }
        }
    }
}

class DummyClock final : public petit::IClock {
public:
    double now_s() const override { return now_; }
    void sleep_s(double seconds) override { now_ += seconds; }

private:
    double now_ = 0.0;
};

// 模拟移动端 1280x720「星球建设 -> 路面」完整物理交互的确定性环境：
// - 槽位乱序解锁（0: 原始沙土路, 1: 复古街区路, 2: 城市柏油路）；
// - 单击地面仅移动绿/红预览框，二次点击绿框中心落单块砖，拖拽跨格连铺；
// - 落砖后底图像素变砖色并点亮右侧 Undo/Save，点 Save 后重置 dirty 并熄灭 Save。
class FakeMobileRoadEnv final : public petit::IFrameSource,
                                public petit::ITouchBackend,
                                public petit::IOcrProvider {
public:
    bp::MobileRoadUiSpec ui{};
    bool in_world_hud = false;
    bool in_planet_build_hub = false;
    bool in_road_mode = true;
    int build_entry_frames_remaining = 0;
    int road_tab_frames_remaining = 0;
    int brush_size = 1;
    int selected_slot = 0;
    bool dirty_unsaved = false;
    int save_clicks = 0;
    int undo_clicks = 0;
    int pave_commits = 0;
    bool drop_pave_commits = false;
    bool bare_snow_ground = false;
    bool single_tap_paves_immediately = false;
    int pan_swipes = 0;
    int drop_every_nth_pan = 0;
    int pan_attempts = 0;
    int fail_stamp_subtab_clicks_remaining = 0;
    double pan_speed_scale = 1.0;
    int cam_shift_x = 0; // 景物相对初始帧的像素偏移（镜头向右移则景物向左移 cam_shift_x < 0）
    int cam_shift_y = 0;
    // 复现 MuMu v4 #40 ZERO_MOTION 帧缓冲延迟竞态：第 N 次摇杆移镜后的首帧抓图返回移镜前旧画面，次帧才生效位移
    int delay_every_nth_pan = 0;
    int pending_shift_frames = 0;
    int pending_cam_shift_x = 0;
    int pending_cam_shift_y = 0;
    int delayed_pans_injected = 0;
    const DummyClock* sim_clock = nullptr;
    bool joy_holding = false;
    int joy_start_x = 0;
    int joy_start_y = 0;
    int joy_cur_x = 0;
    int joy_cur_y = 0;
    double joy_move_t = 0.0;
    petit::Point cursor{-1, -1};
    bool in_stamp_subtab = false;
    bool in_stamp_greenfield = false;
    int stamp_slot = 0;
    int stamp_rot = 0;
    int stamp_wrong_brush_count = 0;
    int left_joystick_hijack_clicks = 0;
    // Tab #3 山体 / Tab #4 河流 3D 多层仿真（active_top_tab: 0=路面, 1=山体, 2=河流；tool_positive: true='+' / false='-'）
    int active_top_tab = 0;
    bool tool_positive = true;
    bool simulate_elevation_parallax = false;
    bool simulate_3d_raycast_occlusion = false;
    bool simulate_dual_vertex_cell_grid = false;
    int baseline_level = 2;
    std::map<std::pair<int, int>, int> elevation_cells;
    std::set<std::pair<int, int>> water_cells;
    std::map<std::pair<int, int>, std::pair<int, int>> stamped_cells;
    std::vector<std::string> slot_names = {"原始沙土路", "复古街区路", "城市柏油路"};
    std::set<std::pair<int, int>> blocked_screen_cells;
    std::map<std::pair<int, int>, std::string> paved_cells;
    std::vector<std::map<std::pair<int, int>, std::string>> undo_stack;

    FakeMobileRoadEnv() : base_ground_(1280, 720, petit::PixelFormat::BGR24, 215) {
        // 构造含高对比度特征点的雪地背景，确保移镜后互相关可精确测出 (cam_shift_x, cam_shift_y)
        for (int y = 0; y < 720; y += 8) {
            for (int x = 0; x < 1280; x += 8) {
                const std::uint8_t v = static_cast<std::uint8_t>(205 + ((x / 8 + y / 8) % 3) * 8);
                fill_rect_bgr(base_ground_, {x, y, 8, 8}, v, static_cast<std::uint8_t>(v - 5), static_cast<std::uint8_t>(v - 10));
            }
        }
    }

    int cell_level_at(std::pair<int, int> cr) const {
        const auto it = elevation_cells.find(cr);
        return (it != elevation_cells.end()) ? it->second : baseline_level;
    }

    petit::Point cell_center_px_at_level(std::pair<int, int> cr, int lvl, bool is_vertex = false) const {
        const double ox = is_vertex ? -0.5 : 0.0;
        const double oy = is_vertex ? +0.5 : 0.0; // row 向下(南)递增，gz-0.5 <=> row+0.5
        const double bx = 590.0 + static_cast<double>(cam_shift_x) + (static_cast<double>(cr.first) + ox) * 76.0;
        const double by = 270.0 + static_cast<double>(cam_shift_y) + (static_cast<double>(cr.second) + oy) * 60.0;
        if (!simulate_elevation_parallax || lvl == baseline_level) {
            return {static_cast<int>(std::lround(bx)), static_cast<int>(std::lround(by))};
        }
        const int dl = lvl - baseline_level;
        const double sx = 640.0 + (bx - 640.0) * (1.0 + dl * ui.elevation_parallax_x_scale_per_level);
        const double sy = by + dl * ui.elevation_parallax_y_px_per_level;
        return {static_cast<int>(std::lround(sx)), static_cast<int>(std::lround(sy))};
    }

    // 真实游戏规则：路面/印花格 (c, r) 必须其四周 4 个 F6 顶点 (c,r), (c+1,r), (c,r-1), (c+1,r-1) 高程完全一致才可铺！
    bool is_road_cell_flat_4_corners(std::pair<int, int> cr) const {
        if (!simulate_dual_vertex_cell_grid) return true;
        const int l00 = cell_level_at({cr.first, cr.second});
        const int l10 = cell_level_at({cr.first + 1, cr.second});
        const int l01 = cell_level_at({cr.first, cr.second - 1});
        const int l11 = cell_level_at({cr.first + 1, cr.second - 1});
        return l00 == l10 && l00 == l01 && l00 == l11;
    }

    std::pair<int, int> snap_grid(petit::Point pt) const {
        const bool is_vertex = simulate_dual_vertex_cell_grid && (active_top_tab == 1 || active_top_tab == 2);
        if (simulate_elevation_parallax) {
            const double ox = is_vertex ? -0.5 : 0.0;
            const double oy = is_vertex ? +0.5 : 0.0;
            const int approx_c = static_cast<int>(std::lround((pt.x - (590.0 + cam_shift_x)) / 76.0 - ox));
            const int approx_r = static_cast<int>(std::lround((pt.y - (270.0 + cam_shift_y)) / 60.0 - oy));
            // 真实 3D 相机前景射线遮挡模拟（南向北俯视）：
            // r 越大越靠南（前景），lvl 越高越向屏幕上方（北侧）投影遮挡；
            // 若点击点落在更靠南的已抬升高块 3D 顶面或立面投影盒内，射线会被前景高块优先拦截（复现 MuMu 叠塔与北护城河遮挡）！
            if (simulate_3d_raycast_occlusion) {
                for (int r = approx_r + 2; r >= approx_r - 2; --r) {
                    for (int c = approx_c - 2; c <= approx_c + 2; ++c) {
                        const auto cr = std::make_pair(c, r);
                        const int lvl = cell_level_at(cr);
                        if (lvl <= baseline_level) continue;
                        const auto cp = cell_center_px_at_level(cr, lvl, is_vertex);
                        const auto bp = cell_center_px_at_level(cr, baseline_level, is_vertex);
                        if (std::abs(pt.x - cp.x) <= 36 && pt.y >= cp.y - 28 && pt.y <= bp.y + 28) {
                            return cr;
                        }
                    }
                }
            }
            // 按实机 3D 拾取逻辑：在邻域内寻找视差投影中心最接近点击点的真实高程格/顶点
            std::pair<int, int> best{0, 0};
            double best_d = 1e18;
            for (int r = approx_r - 2; r <= approx_r + 2; ++r) {
                for (int c = approx_c - 2; c <= approx_c + 2; ++c) {
                    const auto cr = std::make_pair(c, r);
                    const auto cp = cell_center_px_at_level(cr, cell_level_at(cr), is_vertex);
                    const double d = std::hypot(static_cast<double>(cp.x - pt.x), static_cast<double>(cp.y - pt.y));
                    if (d < best_d) {
                        best_d = d;
                        best = cr;
                    }
                }
            }
            return best;
        }
        // 步距 76x60，初始锚点对齐 (590, 270) 并随镜头平移同步偏移
        const int col = static_cast<int>(std::lround((pt.x - (590.0 + cam_shift_x)) / 76.0));
        const int row = static_cast<int>(std::lround((pt.y - (270.0 + cam_shift_y)) / 60.0));
        return {col, row};
    }

    petit::Point cell_center_px(std::pair<int, int> cr) const {
        const bool is_vertex = simulate_dual_vertex_cell_grid && (active_top_tab == 1 || active_top_tab == 2);
        return cell_center_px_at_level(cr, cell_level_at(cr), is_vertex);
    }

    petit::Result<petit::Image> capture() override {
        if (build_entry_frames_remaining > 0) {
            --build_entry_frames_remaining;
            if (build_entry_frames_remaining == 0) {
                in_planet_build_hub = true;
            }
        }
        if (road_tab_frames_remaining > 0) {
            --road_tab_frames_remaining;
            if (road_tab_frames_remaining == 0) {
                in_road_mode = true;
            }
        }
        if (pending_cam_shift_x != 0 || pending_cam_shift_y != 0) {
            if (pending_shift_frames > 0) {
                --pending_shift_frames;
            } else {
                cam_shift_x += pending_cam_shift_x;
                cam_shift_y += pending_cam_shift_y;
                if (rect_contains(ui.safe_viewport, cursor)) {
                    cursor.x += pending_cam_shift_x;
                    cursor.y += pending_cam_shift_y;
                }
                pending_cam_shift_x = 0;
                pending_cam_shift_y = 0;
            }
        }
        petit::Image frame = base_ground_;
        if (bare_snow_ground) {
            // 纯冷白雪地（无任何自然地貌锚点，仅已铺路砖与微弱暗角）：复现雪原空白区跨视口移镜防假 ZERO_MOTION
            fill_rect_bgr(frame, {0, 0, 1280, 720}, 246, 224, 206);
        } else {
            // 叠加随镜头平移的非周期哈希自然地貌锚点（树影/石块/花丛，供抗云朵互相关精准测量移镜位移）
            for (int r = -4; r < 20; ++r) {
                for (int c = -4; c < 30; ++c) {
                    const std::uint32_t h = static_cast<std::uint32_t>(r * 73856093) ^
                                            static_cast<std::uint32_t>(c * 19349663) ^ 0x9E3779B9u;
                    if ((h % 5u) == 0u) {
                        const int ox = static_cast<int>((h >> 4) % 21u);
                        const int oy = static_cast<int>((h >> 9) % 19u);
                        const int w = 10 + static_cast<int>((h >> 14) % 14u);
                        const int bh = 10 + static_cast<int>((h >> 18) % 12u);
                        const std::uint8_t shade = static_cast<std::uint8_t>(110 + ((h >> 22) % 70u));
                        fill_rect_bgr(frame, {c * 48 + ox + cam_shift_x, r * 42 + oy + cam_shift_y, w, bh},
                                      shade, static_cast<std::uint8_t>(shade + 12), static_cast<std::uint8_t>(shade + 4));
                    }
                }
            }
        }
        if (!in_road_mode) {
            return petit::Result<petit::Image>::success(std::move(frame));
        }

        // 0. 绘制升降山体与已挖河流（高对比度色块，确保 MAD 与 SLAM 可见；顶点层始终位于 (-0.5,-0.5) 偏移）
        for (const auto& [cr, lvl] : elevation_cells) {
            if (lvl == baseline_level) continue;
            const petit::Point c = cell_center_px_at_level(cr, lvl, simulate_dual_vertex_cell_grid);
            if (lvl > baseline_level) {
                fill_rect_bgr(frame, {c.x - 36, c.y - 28, 72, 56}, 145, 200, 165);
            } else {
                fill_rect_bgr(frame, {c.x - 36, c.y - 28, 72, 56}, 130, 150, 120);
            }
        }
        for (const auto& cr : water_cells) {
            const petit::Point c = cell_center_px_at_level(cr, cell_level_at(cr), simulate_dual_vertex_cell_grid);
            fill_rect_bgr(frame, {c.x - 34, c.y - 26, 68, 52}, 150, 145, 25); // BGR 青蓝水体
        }

        // 1. 绘制已铺路面（棕色/红陶色，确保前后帧 MAD 显著 > 20；路面层始终位于格子中心）
        for (const auto& [cr, mat] : paved_cells) {
            const petit::Point c = cell_center_px_at_level(cr, cell_level_at(cr), false);
            if (mat == "原始沙土路") {
                fill_rect_bgr(frame, {c.x - 36, c.y - 28, 72, 56}, 78, 163, 241);
            } else if (mat == "复古街区路") {
                fill_rect_bgr(frame, {c.x - 36, c.y - 28, 72, 56}, 78, 133, 218);
            } else if (mat == "耕种土路") {
                fill_rect_bgr(frame, {c.x - 36, c.y - 28, 72, 56}, 32, 73, 136);
            } else if (mat == "绿色棋格路") {
                fill_rect_bgr(frame, {c.x - 36, c.y - 28, 72, 56}, 170, 193, 128);
            } else {
                fill_rect_bgr(frame, {c.x - 36, c.y - 28, 72, 56}, 70, 70, 81);
            }
        }

        // 2. 绘制底部深色材质条 + 当前选中槽位的金色高亮边框（仅路面页签有材质抽屉）
        if (active_top_tab == 0) {
            fill_rect_bgr(frame, {0, 480, 1280, 240}, 45, 50, 58);
            if (selected_slot >= 0 && selected_slot < static_cast<int>(slot_names.size())) {
                const int sx = static_cast<int>(std::lround(ui.slot_first_x + selected_slot * ui.slot_step_x));
                draw_border_bgr(frame,
                                {sx - ui.slot_box_w / 2, ui.slot_center_y - ui.slot_box_h / 2, ui.slot_box_w, ui.slot_box_h},
                                6, 40, 210, 250); // BGR 金色 -> HSV H~25, S~214, V~250
            }
        } else {
            fill_rect_bgr(frame, {0, 620, 1280, 100}, 45, 50, 58);
        }

        // 3. 绘制右侧撤销与保存按钮（有未保存改动时点亮为米白实心圆钮）
        if (dirty_unsaved) {
            fill_circle_bgr(frame, ui.undo_btn, ui.right_btn_radius, 232, 238, 244);
            fill_circle_bgr(frame, ui.save_btn, ui.right_btn_radius, 232, 238, 244);
        }

        // 4. 若光标在地面安全视口内，绘制 1x1 或 3x3 绿色/红色预览框
        if (rect_contains(ui.safe_viewport, cursor)) {
            const auto cr = snap_grid(cursor);
            const petit::Point c = cell_center_px(cr);
            const int w = 76 * brush_size;
            const int h = 60 * brush_size;
            const bool is_blk = blocked_screen_cells.count(cr) > 0u;
            if (is_blk) {
                fill_rect_bgr(frame, {c.x - w / 2, c.y - h / 2, w, h}, 40, 50, 235); // BGR 红 -> HSV H~3
            } else {
                fill_rect_bgr(frame, {c.x - w / 2, c.y - h / 2, w, h}, 60, 225, 95); // BGR 绿 -> HSV H~66
            }
        }

        return petit::Result<petit::Image>::success(std::move(frame));
    }

    std::vector<petit::OcrHit> recognize(const petit::ImageView&, const petit::Rect& roi) override {
        std::vector<petit::OcrHit> hits;
        auto intersects = [&](const petit::Rect& target) {
            return !(roi.x + roi.w <= target.x || target.x + target.w <= roi.x ||
                     roi.y + roi.h <= target.y || target.y + target.h <= roi.y);
        };
        if (!in_road_mode) {
            if (in_world_hud && !in_planet_build_hub) {
                const petit::Rect world_lbl{1090, 62, 100, 32};
                if (intersects(world_lbl)) {
                    hits.push_back(petit::OcrHit{"星球建设", world_lbl, 0.99});
                }
            } else if (in_planet_build_hub) {
                if (intersects(ui.top_build_items_label_roi)) {
                    hits.push_back(petit::OcrHit{"物品", ui.top_build_items_label_roi, 0.99});
                }
                if (intersects(ui.bottom_build_subtab_roi)) {
                    hits.push_back(petit::OcrHit{"全部基础家具", ui.bottom_build_subtab_roi, 0.99});
                }
            }
            return hits;
        }
        if (active_top_tab == 0) {
            if (intersects(ui.top_road_label_roi)) {
                hits.push_back(petit::OcrHit{"路面", ui.top_road_label_roi, 0.99});
            }
            if (intersects(ui.tool_label_roi)) {
                hits.push_back(petit::OcrHit{"铺设道路", ui.tool_label_roi, 0.99});
            }
        } else if (active_top_tab == 1) {
            if (intersects(ui.top_terrain_label_roi)) {
                hits.push_back(petit::OcrHit{"山体", ui.top_terrain_label_roi, 0.99});
            }
            if (intersects(ui.tool_label_roi)) {
                hits.push_back(petit::OcrHit{tool_positive ? "改造地形" : "清除地形", ui.tool_label_roi, 0.99});
            }
        } else if (active_top_tab == 2) {
            if (intersects(ui.top_water_label_roi)) {
                hits.push_back(petit::OcrHit{"河流", ui.top_water_label_roi, 0.99});
            }
            if (intersects(ui.tool_label_roi)) {
                hits.push_back(petit::OcrHit{tool_positive ? "改造地形" : "清除地形", ui.tool_label_roi, 0.99});
            }
        }
        if (intersects(ui.brush_label_roi)) {
            hits.push_back(petit::OcrHit{std::to_string(brush_size) + "格", ui.brush_label_roi, 0.99});
        }
        if (intersects(ui.selected_material_name_roi) &&
            selected_slot >= 0 && selected_slot < static_cast<int>(slot_names.size())) {
            hits.push_back(petit::OcrHit{slot_names[static_cast<std::size_t>(selected_slot)],
                                         ui.selected_material_name_roi, 0.99});
        }
        return hits;
    }

    bool touch_down(int contact, int x, int y, int) override {
        if (in_road_mode && contact == 0 &&
            std::hypot(x - ui.pan_joystick_center.x, y - ui.pan_joystick_center.y) <= 45.0) {
            joy_holding = true;
            joy_start_x = x;
            joy_start_y = y;
            joy_cur_x = x;
            joy_cur_y = y;
            joy_move_t = sim_clock ? sim_clock->now_s() : 0.0;
        }
        return true;
    }
    bool touch_move(int contact, int x, int y, int) override {
        if (joy_holding && contact == 0) {
            joy_cur_x = x;
            joy_cur_y = y;
            joy_move_t = sim_clock ? sim_clock->now_s() : 0.0;
        }
        return true;
    }
    bool touch_up(int contact) override {
        if (joy_holding && contact == 0) {
            joy_holding = false;
            const double dx = static_cast<double>(joy_cur_x - joy_start_x);
            const double dy = static_cast<double>(joy_cur_y - joy_start_y);
            const double norm = std::hypot(dx, dy);
            const double held_s = sim_clock ? std::max(0.0, sim_clock->now_s() - joy_move_t) : 0.30;
            if (norm > 4.0 && held_s > 0.04) {
                ++pan_attempts;
                if (drop_every_nth_pan > 0 && (pan_attempts % drop_every_nth_pan) == 0) {
                    // 复现 MuMu p447 L50/L60/L70：摇杆漏触时画面未动，但绿框光标可能跳到地面中心把裸 ground_mad 撑过 10+；
                    // 验证去光标正射零位移差 ortho_zero_mad 依然能 100% 穿透绿框揪出 ZERO_MOTION！
                    cursor = petit::Point{640, 270};
                    return true;
                }
                const double eff_s = std::max(0.02, held_s - 0.06);
                const int dcx = -static_cast<int>(std::lround((dx / norm) * 210.0 * pan_speed_scale * eff_s));
                const int dcy = -static_cast<int>(std::lround((dy / norm) * 175.0 * pan_speed_scale * eff_s));
                if (delay_every_nth_pan > 0 && pan_attempts >= 6 && ((pan_attempts - 5) % delay_every_nth_pan) == 0) {
                    // 首帧 capture() 仍返回旧画面触发 ZERO_MOTION，次帧（复核等待后）才真正应用移镜位移！
                    pending_cam_shift_x += dcx;
                    pending_cam_shift_y += dcy;
                    pending_shift_frames = 1;
                    ++delayed_pans_injected;
                    ++pan_swipes;
                    return true;
                }
                cam_shift_x += dcx;
                cam_shift_y += dcy;
                if (rect_contains(ui.safe_viewport, cursor)) {
                    cursor.x += dcx;
                    cursor.y += dcy;
                }
                ++pan_swipes;
            }
        }
        return true;
    }

    bool click(int x, int y, int, int) override {
        if (!in_road_mode) {
            if (in_world_hud && !in_planet_build_hub &&
                std::hypot(x - ui.world_planet_build_btn.x, y - ui.world_planet_build_btn.y) <= 36.0) {
                in_world_hud = false;
                build_entry_frames_remaining = 5; // 模拟 ~2.7s 3D 镜头拉远入场动画
                return true;
            }
            if (in_planet_build_hub &&
                std::hypot(x - ui.top_road_tab_btn.x, y - ui.top_road_tab_btn.y) <= 36.0) {
                road_tab_frames_remaining = 2; // 模拟路面页签切换过渡
                return true;
            }
            return true;
        }
        // 顶栏三大施工页签切换（路面 / 山体 / 河流）
        if (std::hypot(x - ui.top_road_tab_btn.x, y - ui.top_road_tab_btn.y) <= 32.0) {
            active_top_tab = 0;
            tool_positive = true;
            in_stamp_subtab = false;
            in_stamp_greenfield = false;
            cursor = {-1, -1};
            return true;
        }
        if (std::hypot(x - ui.top_terrain_tab_btn.x, y - ui.top_terrain_tab_btn.y) <= 32.0) {
            active_top_tab = 1;
            tool_positive = true;
            in_stamp_subtab = false;
            in_stamp_greenfield = false;
            cursor = {-1, -1};
            return true;
        }
        if (std::hypot(x - ui.top_water_tab_btn.x, y - ui.top_water_tab_btn.y) <= 32.0) {
            active_top_tab = 2;
            tool_positive = true;
            in_stamp_subtab = false;
            in_stamp_greenfield = false;
            cursor = {-1, -1};
            return true;
        }
        // 保存按钮与撤销按钮
        if (std::hypot(x - ui.save_btn.x, y - ui.save_btn.y) <= 32.0) {
            if (dirty_unsaved) {
                dirty_unsaved = false;
                undo_stack.clear();
                ++save_clicks;
            }
            return true;
        }
        if (std::hypot(x - ui.undo_btn.x, y - ui.undo_btn.y) <= 32.0) {
            if (!undo_stack.empty()) {
                paved_cells = std::move(undo_stack.back());
                undo_stack.pop_back();
                dirty_unsaved = !undo_stack.empty();
                ++undo_clicks;
            }
            return true;
        }
        // 印花子页签与绿茵场交互（真实模拟 MuMu：单击即落印、切槽重置旋转、返回按钮退回合集）
        if (std::hypot(x - ui.subtab_stamp_btn.x, y - ui.subtab_stamp_btn.y) <= 28.0) {
            if (fail_stamp_subtab_clicks_remaining > 0) {
                --fail_stamp_subtab_clicks_remaining;
                return false; // 模拟 AndroidNativeControlUnitMgr 瞬时 DispatchInputMessage ret=-1
            }
            in_stamp_subtab = true;
            in_stamp_greenfield = false;
            return true;
        }
        if (std::hypot(x - ui.subtab_road_btn.x, y - ui.subtab_road_btn.y) <= 28.0 && !in_stamp_greenfield) {
            in_stamp_subtab = false;
            return true;
        }
        if (in_stamp_subtab && !in_stamp_greenfield &&
            std::hypot(x - ui.stamp_greenfield_card_btn.x, y - ui.stamp_greenfield_card_btn.y) <= 45.0) {
            in_stamp_greenfield = true;
            stamp_slot = 0;
            stamp_rot = 0;
            return true;
        }
        if (in_stamp_greenfield) {
            if (std::hypot(x - ui.stamp_back_btn.x, y - ui.stamp_back_btn.y) <= 28.0) {
                in_stamp_greenfield = false;
                return true;
            }
            if (std::hypot(x - ui.stamp_rotate_btn.x, y - ui.stamp_rotate_btn.y) <= 45.0) {
                stamp_rot = (stamp_rot + 1) % 4;
                cursor = {-1, -1};
                return true;
            }
            if (std::abs(y - ui.stamp_slot_y) <= 52) {
                const int idx = static_cast<int>(std::lround((x - ui.stamp_slot_first_x) / ui.stamp_slot_step_x));
                if (idx >= 0 && idx <= 4) {
                    stamp_slot = idx;
                    stamp_rot = 0;
                }
                return true;
            }
            if (rect_contains(ui.safe_viewport, petit::Point{x, y})) {
                if (brush_size != 1) {
                    ++stamp_wrong_brush_count;
                }
                const auto cr = snap_grid({x, y});
                stamped_cells[cr] = {stamp_slot, stamp_rot};
                cursor = cell_center_px(cr);
                dirty_unsaved = true;
            }
            return true;
        }
        // 底部工具切换（移动物品清掉地面绿框，保留材质选中态；+ / - 切换改造与清除）
        if (std::abs(y - ui.tool_move_btn.y) <= 28) {
            if (std::abs(x - ui.tool_move_btn.x) <= 32) { cursor = {-1, -1}; return true; }
            if (std::abs(x - ui.tool_pave_btn.x) <= 32) { tool_positive = true; return true; }
            if (std::abs(x - ui.tool_clear_btn.x) <= 32) { tool_positive = false; return true; }
        }
        // 笔刷滑块三档
        if (std::abs(y - ui.brush_1_pt.y) <= 28) {
            if (std::abs(x - ui.brush_1_pt.x) <= 32) { brush_size = 1; return true; }
            if (std::abs(x - ui.brush_2_pt.x) <= 32) { brush_size = 2; return true; }
            if (std::abs(x - ui.brush_3_pt.x) <= 32) { brush_size = 3; return true; }
        }
        // 底部材质槽位（仅路面页签有效）
        if (active_top_tab == 0 && std::abs(y - ui.slot_center_y) <= 56) {
            const int idx = static_cast<int>(std::lround((x - ui.slot_first_x) / ui.slot_step_x));
            if (idx >= 0 && idx < static_cast<int>(slot_names.size())) {
                selected_slot = idx;
            } else {
                selected_slot = -1;
            }
            return true;
        }
        // 模拟 MuMu 实机左侧平移摇杆隐藏触控区（x<=295, y∈[210, 440]）：
        // 任何落入该区的单击都会被游戏劫持为瞬时摇杆推杆，强行向东北移镜（景物左移 35px、下移 28px）！
        if (x <= 295 && y >= 210 && y <= 440) {
            ++left_joystick_hijack_clicks;
            cam_shift_x -= 35;
            cam_shift_y += 28;
            return true;
        }
        // 中性停泊或地面预览/二次点击落砖
        const petit::Point pt{x, y};
        if (std::hypot(x - ui.neutral_park_pt.x, y - ui.neutral_park_pt.y) <= 25.0 ||
            std::hypot(x - ui.neutral_park_alt_pt.x, y - ui.neutral_park_alt_pt.y) <= 25.0) {
            cursor = {-1, -1};
            return true;
        }
        if (rect_contains(ui.safe_viewport, pt)) {
            const auto cr = snap_grid(pt);
            if (active_top_tab == 1) {
                // Tab #3 山体：单击立刻升降 1 层（清除格上原有路砖）；
                // 真实双格网下 3 格笔刷以点击点为东北角展开 [-2..0]x[0..2]（row 向南递增）！
                const int dx0 = (brush_size == 3) ? (simulate_dual_vertex_cell_grid ? -2 : -1) : 0;
                const int dx1 = (brush_size == 3) ? (simulate_dual_vertex_cell_grid ? 0 : 1) : 0;
                const int dy0 = (brush_size == 3) ? (simulate_dual_vertex_cell_grid ? 0 : -1) : 0;
                const int dy1 = (brush_size == 3) ? (simulate_dual_vertex_cell_grid ? 2 : 1) : 0;
                const int delta = tool_positive ? 1 : -1;
                for (int dx = dx0; dx <= dx1; ++dx) {
                    for (int dy = dy0; dy <= dy1; ++dy) {
                        const auto key = std::make_pair(cr.first + dx, cr.second + dy);
                        const int cur = cell_level_at(key);
                        const int nxt = std::clamp(cur + delta, 0, 4);
                        if (nxt != cur) {
                            elevation_cells[key] = nxt;
                            paved_cells.erase(key);
                            dirty_unsaved = true;
                        }
                    }
                }
                cursor = cell_center_px(cr);
                return true;
            }
            if (active_top_tab == 2) {
                // Tab #4 河流：单击立刻挖河(+)或填平(-)，3 格笔刷同样以点击点为东北角展开 [-2..0]x[0..2]
                const int dx0 = (brush_size == 3) ? (simulate_dual_vertex_cell_grid ? -2 : -1) : 0;
                const int dx1 = (brush_size == 3) ? (simulate_dual_vertex_cell_grid ? 0 : 1) : 0;
                const int dy0 = (brush_size == 3) ? (simulate_dual_vertex_cell_grid ? 0 : -1) : 0;
                const int dy1 = (brush_size == 3) ? (simulate_dual_vertex_cell_grid ? 2 : 1) : 0;
                for (int dx = dx0; dx <= dx1; ++dx) {
                    for (int dy = dy0; dy <= dy1; ++dy) {
                        const auto key = std::make_pair(cr.first + dx, cr.second + dy);
                        if (tool_positive) {
                            water_cells.insert(key);
                            paved_cells.erase(key);
                            dirty_unsaved = true;
                        } else {
                            if (water_cells.erase(key) > 0u) dirty_unsaved = true;
                        }
                    }
                }
                cursor = cell_center_px(cr);
                return true;
            }
            const bool blocked_cell = (blocked_screen_cells.count(cr) > 0u) || !is_road_cell_flat_4_corners(cr);
            const bool already_same = rect_contains(ui.safe_viewport, cursor) && snap_grid(cursor) == cr;
            if ((single_tap_paves_immediately || already_same) && !blocked_cell) {
                if (!drop_pave_commits) {
                    commit_stamp_at(cr);
                }
                cursor = cell_center_px(cr);
            } else {
                cursor = cell_center_px(cr);
            }
        }
        return true;
    }

    bool swipe(int x1, int y1, int x2, int y2, int duration_ms, int, int) override {
        if (!in_road_mode) return true;
        // 左侧镜头平移摇杆（与实测物理一致：摇杆向右推 -> 镜头向右 -> 景物向左 shift < 0）
        if (std::hypot(x1 - ui.pan_joystick_center.x, y1 - ui.pan_joystick_center.y) <= 45.0) {
            const double dx = static_cast<double>(x2 - x1);
            const double dy = static_cast<double>(y2 - y1);
            const double norm = std::hypot(dx, dy);
            if (norm > 4.0) {
                const double sec = std::max(0.1, static_cast<double>(duration_ms) / 1000.0);
                cam_shift_x -= static_cast<int>(std::lround((dx / norm) * 115.0 * sec));
                cam_shift_y -= static_cast<int>(std::lround((dy / norm) * 105.0 * sec));
                ++pan_swipes;
            }
            return true;
        }
        // 笔刷滑块拖动
        if (std::abs(y1 - ui.brush_1_pt.y) <= 30 && std::abs(y2 - ui.brush_1_pt.y) <= 30) {
            if (std::abs(x2 - ui.brush_3_pt.x) <= 36) brush_size = 3;
            else if (std::abs(x2 - ui.brush_2_pt.x) <= 36) brush_size = 2;
            else if (std::abs(x2 - ui.brush_1_pt.x) <= 36) brush_size = 1;
            return true;
        }
        // 地面连铺拖拽
        if (rect_contains(ui.safe_viewport, {x1, y1}) && rect_contains(ui.safe_viewport, {x2, y2})) {
            const auto c1 = snap_grid({x1, y1});
            const auto c2 = snap_grid({x2, y2});
            const int steps = std::max(1, std::max(std::abs(c2.first - c1.first), std::abs(c2.second - c1.second)));
            for (int s = 0; s <= steps; ++s) {
                const int cx = c1.first + (c2.first - c1.first) * s / steps;
                const int cy = c1.second + (c2.second - c1.second) * s / steps;
                commit_stamp_at({cx, cy});
            }
            cursor = cell_center_px(c2);
        }
        return true;
    }

private:
    void commit_stamp_at(std::pair<int, int> center_cr) {
        if (selected_slot < 0 || selected_slot >= static_cast<int>(slot_names.size())) return;
        const std::string& mat = slot_names[static_cast<std::size_t>(selected_slot)];
        const int half = (brush_size == 3) ? 1 : 0;
        bool changed = false;
        std::map<std::pair<int, int>, std::string> prev_state = paved_cells;
        for (int dx = -half; dx <= half; ++dx) {
            for (int dy = -half; dy <= half; ++dy) {
                const auto key = std::make_pair(center_cr.first + dx, center_cr.second + dy);
                auto it = paved_cells.find(key);
                if (it == paved_cells.end() || it->second != mat) {
                    paved_cells[key] = mat;
                    changed = true;
                }
            }
        }
        if (changed) {
            undo_stack.push_back(std::move(prev_state));
            dirty_unsaved = true;
        }
        ++pave_commits;
    }

    petit::Image base_ground_;
};

void test_catalog_and_vision_primitives() {
    // 1. 29 材质表与 OCR 文本匹配
    const auto catalog = bp::load_road_material_catalog(nullptr);
    CHECK(catalog.size() == 29u);
    const auto retro = bp::resolve_road_material_text(" 复古街区路 ", catalog);
    CHECK(retro.has_value() && retro->id == "tile-21-retro-street");
    const auto raw_sand = bp::resolve_road_material_text("原始沙土路", catalog);
    CHECK(raw_sand.has_value() && raw_sand->id == "tile-01-raw-sand");
    const auto asphalt = bp::resolve_road_material_text("AA", catalog);
    CHECK(asphalt.has_value() && asphalt->id == "tile-26-urban-asphalt");

    // 2. 金色高亮选中框与右侧保存钮点亮检测
    petit::Image img(1280, 720, petit::PixelFormat::BGR24, 50);
    CHECK(!bp::has_gold_selection_frame(img.view(), {186, 548}));
    draw_border_bgr(img, {186 - 52, 548 - 54, 104, 108}, 6, 35, 210, 250);
    CHECK(bp::has_gold_selection_frame(img.view(), {186, 548}));

    CHECK(!bp::is_right_action_button_lit(img.view(), {1212, 402}));
    fill_circle_bgr(img, {1212, 402}, 26, 232, 238, 244);
    CHECK(bp::is_right_action_button_lit(img.view(), {1212, 402}));

    // 3. 绿色预览框与红框阻挡重叠 >= 0.08 强制判 blocked
    fill_rect_bgr(img, {440, 228, 76, 60}, 60, 220, 90);
    const auto gprobe = bp::probe_road_preview_box(img.view(), {478, 258});
    CHECK(gprobe.found && !gprobe.blocked);
    CHECK(std::abs(gprobe.bbox.w - 76) <= 2 && std::abs(gprobe.bbox.h - 60) <= 2);

    // 覆盖 20% 红色障碍像素 -> 强制判 blocked
    fill_rect_bgr(img, {440, 228, 30, 35}, 30, 40, 235);
    const auto rprobe = bp::probe_road_preview_box(img.view(), {478, 258});
    CHECK(rprobe.found && rprobe.blocked && rprobe.red_overlap_ratio >= 0.08);

    // 4. 抗云朵 3x3 子块互相关移镜位移测量
    petit::Image f1(1280, 720, petit::PixelFormat::BGR24, 110);
    petit::Image f2(1280, 720, petit::PixelFormat::BGR24, 110);
    auto stamp_pattern = [](petit::Image& dst, int ox, int oy) {
        for (int r = 0; r < 14; ++r) {
            for (int c = 0; c < 24; ++c) {
                if ((r * 7 + c * 13) % 5 == 0) {
                    fill_rect_bgr(dst, {c * 50 + ox, r * 45 + oy, 22, 18}, 40, 90, 200);
                } else if ((r + c) % 3 == 0) {
                    fill_rect_bgr(dst, {c * 50 + ox + 12, r * 45 + oy + 8, 14, 14}, 210, 180, 60);
                }
            }
        }
    };
    stamp_pattern(f1, 0, 0);
    stamp_pattern(f2, 32, -16);
    const auto shift = bp::measure_camera_shift_px(f1.view(), f2.view());
    CHECK(shift.has_value());
    if (shift.has_value()) {
        CHECK(std::abs(shift->first - 32.0) <= 4.0);
        CHECK(std::abs(shift->second - (-16.0)) <= 4.0);
    }
}

void test_full_live_construction_and_idempotent_resume() {
    ScopedTempDir tmp("live_run");
    FakeMobileRoadEnv env;
    DummyClock clock;
    env.sim_clock = &clock;
    petit::TouchGuard guard(env, petit::capability_for_backend(petit::BackendMode::Root), &clock);
    petit::CoordMapper mapper(1280, 720);

    petit::TaskContext ctx{};
    ctx.frames = &env;
    ctx.touch = &guard;
    ctx.ocr = &env;
    ctx.clock = &clock;
    ctx.mapper = &mapper;

    // 构造复合铺路计划：
    // - 6x3 = 18 格「原始沙土路」(将自动打包为 2 个相邻 3x3 笔刷并合并为 1 段共线水平拖拽！)
    // - 2 格「复古街区路」(1x1，其中第 2 格设为红框障碍阻挡)
    // - 1 格「度假海浪路」(账号未解锁材质 -> 诚实标 missing_material，绝不瞎铺)
    std::vector<bp::RoadCellPlanItem> items;
    for (int dx = 0; dx < 6; ++dx) {
        for (int dz = 0; dz < 3; ++dz) {
            items.push_back({{400 + dx, 200 + dz}, 1, "tile-01-raw-sand", "sand", "", "t_sand"});
        }
    }
    items.push_back({{400, 199}, 1, "tile-21-retro-street", "terracotta", "", "t_retro_ok"});
    items.push_back({{402, 199}, 1, "tile-21-retro-street", "terracotta", "", "t_retro_blocked"});
    items.push_back({{404, 199}, 1, "tile-22-resort-wave", "cyan", "", "t_locked"});

    bp::RoadBuildPlan plan = bp::compile_road_build_plan(items);
    CHECK(plan.stamp_3x3_count == 2u);
    CHECK(plan.stamp_1x1_count == 3u);

    // 锚点统一为全蓝图包围盒几何中心：gx in [400..405] -> 402, gz in [199..202] -> 200 -> 屏幕 (590, 270) = 格 (0, 0)；
    // 因此 (402, 199) 相对锚点偏移 (0, -1) -> 屏幕列 0, 行 +1（gz 越小屏幕越靠下）
    env.blocked_screen_cells.insert({0, 1});

    bp::BlueprintBuildResult b0{};
    b0.pack_id = "test_road_art";
    b0.pack_name = "测试路砖画";
    b0.blueprint_id = "test_road_art";
    b0.revision = 1;
    b0.calibration_gate_blocked = true;
    b0.road_plan = plan;

    bp::BlueprintBuildConfig cfg{};
    cfg.execution_mode = bp::BlueprintExecutionMode::VerifiedBatch;
    cfg.batch_limit = 5; // 5 * 9 = 45 格上限，足以一轮跑完 21 格
    cfg.overrides_dir = tmp.path / "overrides";

    // 第 1 轮：实机自动建设
    const auto r1 = bp::run_blueprint_live_construction(ctx, cfg, b0);
    if (r1.verified_cells != 19u || r1.blocked_cells != 1u) {
        std::cerr << "[DIAG r1] ok=" << r1.ok << " code=" << r1.stop_code
                  << " verified=" << r1.verified_cells << " blocked=" << r1.blocked_cells
                  << " missing=" << r1.missing_material_cells << " pans=" << r1.camera_pans
                  << " cam_shift=(" << env.cam_shift_x << "," << env.cam_shift_y << ")"
                  << " H=" << r1.calibration.has_homography << " rms=" << r1.calibration.homography_rms_px
                  << " cam_anchor=(" << r1.calibration.cam_anchor_gx << "," << r1.calibration.cam_anchor_gz << ")"
                  << " vx=" << r1.calibration.pan_px_per_sec_x << " vy=" << r1.calibration.pan_px_per_sec_y
                  << " bx=" << r1.calibration.pan_bias_px_x << " by=" << r1.calibration.pan_bias_px_y << "\n";
        for (const auto& kv : env.paved_cells) {
            std::cerr << "  paved (" << kv.first.first << "," << kv.first.second << ")=" << kv.second << "\n";
        }
    }
    CHECK(r1.ok);
    CHECK(r1.calibration_passed);
    CHECK(r1.verified_cells == 19u);        // 18 格沙土 + 1 格复古街区（含自动左摇杆移镜拉入视口！）
    CHECK(r1.blocked_cells == 1u);          // 1 格红框障碍诚实跳过
    CHECK(r1.camera_pans >= 1u);            // 确认跨视口时自动调用了左摇杆平滑移镜
    CHECK(env.pan_swipes >= 1);
    CHECK(r1.missing_material_cells == 1u); // 1 格未解锁度假海浪路诚实上报
    CHECK(r1.missing_materials.size() == 1u && r1.missing_materials[0] == "tile-22-resort-wave");
    CHECK(r1.save_commits >= 1u);
    CHECK(env.save_clicks >= 1);
    CHECK(r1.saved_in_game);
    CHECK(!env.dirty_unsaved);

    // 核验 execution_journal.json 落盘
    const auto journal = bp::load_live_execution_journal(cfg.overrides_dir / "blueprints" / "execution_journal.json");
    CHECK(journal.size() == 20u); // 19 VERIFIED + 1 BLOCKED

    // 第 2 轮：回到同一初始视口续跑同一蓝图 -> 19 个已核实格必须 100% 幂等跳过，原障碍格仍诚实阻断，零重复落砖！
    env.cam_shift_x = 0;
    env.cam_shift_y = 0;
    env.cursor = {-1, -1};
    const int commits_before = env.pave_commits;
    const auto r2 = bp::run_blueprint_live_construction(ctx, cfg, b0);
    if (r2.verified_cells != 0u || r2.blocked_cells != 1u) {
        std::cerr << "[DIAG r2] ok=" << r2.ok << " code=" << r2.stop_code
                  << " verified=" << r2.verified_cells << " blocked=" << r2.blocked_cells
                  << " skipped=" << r2.skipped_journal_cells << " pans=" << r2.camera_pans
                  << " cam_shift=(" << env.cam_shift_x << "," << env.cam_shift_y << ")"
                  << " anchor_px=(" << r2.calibration.anchor_px_x << "," << r2.calibration.anchor_px_y << ")\n";
    }
    CHECK(r2.calibration_passed);
    CHECK(r2.skipped_journal_cells == 19u);
    CHECK(r2.blocked_cells == 1u);
    CHECK(r2.verified_cells == 0u);
    CHECK(env.pave_commits == commits_before);
}

void test_unready_screen_blocks_zero_pave() {
    ScopedTempDir tmp("unready");
    FakeMobileRoadEnv env;
    env.in_road_mode = false; // 画面未处于星球建设路面模式
    DummyClock clock;
    petit::TouchGuard guard(env, petit::capability_for_backend(petit::BackendMode::Root), &clock);
    petit::CoordMapper mapper(1280, 720);

    petit::TaskContext ctx{};
    ctx.frames = &env;
    ctx.touch = &guard;
    ctx.ocr = &env;
    ctx.clock = &clock;
    ctx.mapper = &mapper;

    bp::BlueprintBuildResult b0{};
    b0.blueprint_id = "safe_guard";
    b0.revision = 1;
    b0.road_plan = bp::compile_road_build_plan({{{400, 200}, 1, "tile-01-raw-sand", "sand", "", "t1"}});

    bp::BlueprintBuildConfig cfg{};
    cfg.execution_mode = bp::BlueprintExecutionMode::VerifiedBatch;
    cfg.overrides_dir = tmp.path / "overrides";

    const auto r = bp::run_blueprint_live_construction(ctx, cfg, b0);
    CHECK(!r.ok);
    CHECK(!r.calibration_passed);
    CHECK(r.stop_code == "road_mode_not_ready");
    CHECK(r.verified_cells == 0u);
    CHECK(env.pave_commits == 0);
}

void test_delayed_world_entry_animation_and_pave() {
    ScopedTempDir tmp("delayed_entry");
    FakeMobileRoadEnv env;
    env.in_road_mode = false;
    env.in_world_hud = true; // 模拟主世界起步 + 5 帧 3D 镜头拉远动画 + 2 帧路面切换延迟
    DummyClock clock;
    petit::TouchGuard guard(env, petit::capability_for_backend(petit::BackendMode::Root), &clock);
    petit::CoordMapper mapper(1280, 720);

    petit::TaskContext ctx{};
    ctx.frames = &env;
    ctx.touch = &guard;
    ctx.ocr = &env;
    ctx.clock = &clock;
    ctx.mapper = &mapper;

    bp::BlueprintBuildResult b0{};
    b0.pack_id = "delayed_entry_pack";
    b0.blueprint_id = "delayed_entry_bp";
    b0.revision = 1;
    b0.road_plan = bp::compile_road_build_plan({
        {{400, 200}, 1, "tile-01-raw-sand", "sand", "", "t1"},
        {{401, 200}, 1, "tile-21-retro-street", "terracotta", "", "t2"},
    });

    bp::BlueprintBuildConfig cfg{};
    cfg.execution_mode = bp::BlueprintExecutionMode::VerifiedBatch;
    cfg.batch_limit = 5;
    cfg.overrides_dir = tmp.path / "overrides";

    const auto r = bp::run_blueprint_live_construction(ctx, cfg, b0);
    CHECK(r.ok);
    CHECK(r.calibration_passed);
    CHECK(r.verified_cells == 2u);
    CHECK(r.saved_in_game);
    CHECK(env.in_road_mode);
}

void test_material_replace_keeps_identical_anchor_and_same_material_noop() {
    ScopedTempDir tmp("replace_anchor");
    FakeMobileRoadEnv env;
    DummyClock clock;
    petit::TouchGuard guard(env, petit::capability_for_backend(petit::BackendMode::Root), &clock);
    petit::CoordMapper mapper(1280, 720);

    petit::TaskContext ctx{};
    ctx.frames = &env;
    ctx.touch = &guard;
    ctx.ocr = &env;
    ctx.clock = &clock;
    ctx.mapper = &mapper;

    // Revision 1: 3x3 复古街区路 (400..402, 198..200) + 3x1 原始沙土路 (403, 198..200)
    // 注意：tile-01-raw-sand 字典序早于 tile-21-retro-street，因此首段是右侧 3x1；
    // 修复后包围盒几何中心锚点应恒为 (401, 199)，不随材质排序漂移！
    std::vector<bp::RoadCellPlanItem> rev1_items;
    for (int gx = 400; gx <= 402; ++gx) {
        for (int gz = 198; gz <= 200; ++gz) {
            rev1_items.push_back({{gx, gz}, 1, "tile-21-retro-street", "terracotta", "", "r3"});
        }
    }
    for (int gz = 198; gz <= 200; ++gz) {
        rev1_items.push_back({{403, gz}, 1, "tile-01-raw-sand", "sand", "", "r1"});
    }

    bp::BlueprintBuildResult b1{};
    b1.pack_id = "replace_invariance";
    b1.blueprint_id = "replace_invariance";
    b1.revision = 1;
    b1.road_plan = bp::compile_road_build_plan(rev1_items);

    bp::BlueprintBuildConfig cfg{};
    cfg.execution_mode = bp::BlueprintExecutionMode::VerifiedBatch;
    cfg.batch_limit = 5;
    cfg.overrides_dir = tmp.path / "overrides";

    const auto r1 = bp::run_blueprint_live_construction(ctx, cfg, b1);
    CHECK(r1.ok);
    CHECK(r1.verified_cells == 12u);
    CHECK(r1.blocked_cells == 0u);
    CHECK(env.paved_cells.size() == 12u);
    CHECK(r1.calibration.anchor_cell.gx == 401 && r1.calibration.anchor_cell.gz == 199);

    std::set<std::pair<int, int>> rev1_coords;
    for (const auto& kv : env.paved_cells) rev1_coords.insert(kv.first);

    // Revision 2: 一键将 复古街区路 -> 原始沙土路（现在 12 格全为原始沙土路，3x3 变为首段；
    // 右侧 3x1 原先已是原始沙土路，同时验证「原点零漂移」与「同材质幂等覆铺不误报 BLOCKED」）
    std::vector<bp::RoadCellPlanItem> rev2_items = rev1_items;
    for (auto& it : rev2_items) {
        it.material_id = "tile-01-raw-sand";
        it.color_id = "sand";
    }
    bp::BlueprintBuildResult b2 = b1;
    b2.revision = 2;
    b2.road_plan = bp::compile_road_build_plan(rev2_items);
    env.cursor = {-1, -1};

    const auto r2 = bp::run_blueprint_live_construction(ctx, cfg, b2);
    CHECK(r2.ok);
    CHECK(r2.verified_cells == 12u);
    CHECK(r2.blocked_cells == 0u);
    CHECK(r2.calibration.anchor_cell.gx == 401 && r2.calibration.anchor_cell.gz == 199);
    CHECK(env.paved_cells.size() == 12u); // 严禁多出任何 1 格偏移残砖！

    std::set<std::pair<int, int>> rev2_coords;
    for (const auto& kv : env.paved_cells) {
        rev2_coords.insert(kv.first);
        CHECK(kv.second == "原始沙土路"); // 12 格全部完整切换为原始沙土路
    }
    CHECK(rev1_coords == rev2_coords);
}

void test_world_tile_bijection_and_require_nav_fail_closed() {
    // 1. world-cell-v1 <-> 缓存岛屿栅格 (208x192, gx_min=320, gz_min=128) 精确双向换算
    const petit::Point ne_tile = bp::world_cell_to_nav_grid_tile({468, 279}, 320, 128, 192);
    CHECK(ne_tile.x == 148 && ne_tile.y == 40);
    const bp::WorldCell roundtrip = bp::nav_grid_pos_to_world_cell(148.4, 40.7, 320, 128, 192);
    CHECK(roundtrip.gx == 468 && roundtrip.gz == 279);

    // 2. 配置解析 navigate_to_target / require_map_navigation / nav_timeout_s / map_checkpoint_density / auto_jump
    const auto parsed_cfg = bp::BlueprintBuildConfig::from_json(
        R"({"execution_mode":"verified_batch","navigate_to_target":true,"require_map_navigation":true,"nav_timeout_s":180,"map_checkpoint_density":"low","auto_jump":false})");
    CHECK(parsed_cfg.parse_ok);
    CHECK(parsed_cfg.navigate_to_target);
    CHECK(parsed_cfg.require_map_navigation);
    CHECK(std::abs(parsed_cfg.nav_timeout_s - 180.0) < 1e-6);
    CHECK(parsed_cfg.map_checkpoint_density == "low");
    CHECK(!parsed_cfg.auto_jump);

    // 3. require_map_navigation=true 且无缓存地图时必须零触控安全拦截，绝不在错误位置盲铺
    ScopedTempDir tmp("require_nav_fail_closed");
    FakeMobileRoadEnv env;
    env.in_road_mode = true;
    DummyClock clock;
    petit::TouchGuard guard(env, petit::capability_for_backend(petit::BackendMode::Root), &clock);
    petit::CoordMapper mapper(1280, 720);

    petit::TaskContext ctx{};
    ctx.frames = &env;
    ctx.touch = &guard;
    ctx.ocr = &env;
    ctx.clock = &clock;
    ctx.mapper = &mapper;

    bp::BlueprintBuildResult b0{};
    b0.pack_id = "ne_target_pack";
    b0.blueprint_id = "ne_target_pack";
    b0.revision = 1;
    b0.road_plan = bp::compile_road_build_plan({{{468, 279}, 1, "tile-01-raw-sand", "sand", "", "t1"}});

    bp::BlueprintBuildConfig cfg{};
    cfg.execution_mode = bp::BlueprintExecutionMode::VerifiedBatch;
    cfg.navigate_to_target = true;
    cfg.require_map_navigation = true;
    cfg.overrides_dir = tmp.path / "overrides";

    const auto r = bp::run_blueprint_live_construction(ctx, cfg, b0);
    CHECK(!r.ok);
    CHECK(r.stop_code == "map_navigation_unavailable");
    CHECK(r.zero_touch_guaranteed);
    CHECK(r.verified_cells == 0u);
    CHECK(env.pave_commits == 0);
}

void test_calibrate_existing_green_cursor_zero_stray_pave() {
    ScopedTempDir tmp("zero_stray_calib");
    FakeMobileRoadEnv env;
    env.in_road_mode = true;
    // 模拟刚进入「星球建设 -> 路面」时默认绿框已停在标定探针点 (590, 270) 且底栏停留在「复古街区路」；
    // 标定阶段绝不可对其做二次点击误落 1 格杂砖！
    env.cursor = {590, 270};
    env.selected_slot = 1; // 复古街区路
    DummyClock clock;
    petit::TouchGuard guard(env, petit::capability_for_backend(petit::BackendMode::Root), &clock);
    petit::CoordMapper mapper(1280, 720);

    petit::TaskContext ctx{};
    ctx.frames = &env;
    ctx.touch = &guard;
    ctx.ocr = &env;
    ctx.clock = &clock;
    ctx.mapper = &mapper;

    bp::BlueprintBuildResult b0{};
    b0.pack_id = "single_sand_only";
    b0.blueprint_id = "single_sand_only";
    b0.revision = 1;
    // 仅要求在 (400, 200) 与 (402, 200) 铺 2 格「原始沙土路」（与中心锚点 (401, 200) 不同，便于验证 (401,200) 零杂砖）
    b0.road_plan = bp::compile_road_build_plan({
        {{400, 200}, 1, "tile-01-raw-sand", "sand", "", "t0"},
        {{402, 200}, 1, "tile-01-raw-sand", "sand", "", "t2"},
    });

    bp::BlueprintBuildConfig cfg{};
    cfg.execution_mode = bp::BlueprintExecutionMode::VerifiedBatch;
    cfg.batch_limit = 5;
    cfg.overrides_dir = tmp.path / "overrides";

    const auto r = bp::run_blueprint_live_construction(ctx, cfg, b0);
    CHECK(r.ok);
    CHECK(r.verified_cells == 2u);
    CHECK(env.paved_cells.size() == 2u); // 严禁在中心锚点 (401,200) 误落任何「复古街区路」杂砖！
    for (const auto& kv : env.paved_cells) {
        CHECK(kv.second == "原始沙土路");
    }
}

void test_large_perler_bead_multi_pan_zero_drift_and_stamps() {
    // 1. 验证 15 种有向白线印花 1-to-1 映射
    const std::array<std::string_view, 15> all_stamps = {
        "line_v", "line_h", "tee_e", "tee_s", "tee_w", "tee_n", "cross",
        "corner_se", "corner_sw", "corner_nw", "corner_ne",
        "arc_se", "arc_sw", "arc_nw", "arc_ne",
    };
    for (auto sid : all_stamps) {
        const auto m = bp::resolve_white_line_stamp_slot(sid);
        CHECK(m.has_value());
        if (m) {
            CHECK(m->slot_index >= 0 && m->slot_index <= 4);
            CHECK(m->rotations >= 0 && m->rotations <= 3);
        }
    }

        // 2. 复杂 10x8 = 80 格拼豆多色像素画 + 32 格闭环有向白线围栏印花，横跨多视口强制多次 X/Y 左摇杆平移
    // 同时验证 3x3 透视单应性矩阵在 MuMu 12 点实测数据上 RMS < 3.0px！
    {
        const std::vector<std::pair<std::pair<double, double>, std::pair<double, double>>> mumu_pts = {
            {{-3, 2}, {445.72, 139.11}},  {{0, 2}, {650.78, 141.89}},  {{3, 2}, {868.57, 149.81}},
            {{-3, 0}, {428.72, 264.17}},  {{0, 0}, {647.12, 271.09}},  {{3, 0}, {874.97, 277.92}},
            {{-3, -2}, {412.36, 402.29}}, {{0, -2}, {644.83, 409.96}}, {{3, -2}, {877.55, 412.00}},
            {{1, 0}, {723.75, 274.79}},   {{0, 1}, {651.67, 204.81}},  {{0, -1}, {646.20, 339.28}},
        };
        std::array<double, 9> hm{}, inv_hm{};
        double rms = 999.0;
        CHECK(bp::fit_road_viewport_homography(mumu_pts, hm, inv_hm, rms));
        CHECK(rms < 3.0);
        bp::RoadViewportCalibration hc{};
        hc.has_homography = true;
        hc.homography = hm;
        hc.inv_homography = inv_hm;
        hc.cam_anchor_gx = 450.0;
        hc.cam_anchor_gz = 280.0;
        const petit::Point p_ne = hc.world_to_screen({453, 282});
        CHECK(std::abs(p_ne.x - 869) <= 4);
        CHECK(std::abs(p_ne.y - 150) <= 4);
        const auto back = hc.screen_to_world_rel(868.57, 149.81);
        CHECK(back.has_value());
        if (back) {
            CHECK(std::abs(back->first - 3.0) < 0.08);
            CHECK(std::abs(back->second - 2.0) < 0.08);
        }
    }

    ScopedTempDir tmp("perler_bead_80");
    FakeMobileRoadEnv env;
    DummyClock clock;
    env.sim_clock = &clock;
    petit::TouchGuard guard(env, petit::capability_for_backend(petit::BackendMode::Root), &clock);
    petit::CoordMapper mapper(1280, 720);

    petit::TaskContext ctx{};
    ctx.frames = &env;
    ctx.touch = &guard;
    ctx.ocr = &env;
    ctx.clock = &clock;
    ctx.mapper = &mapper;

    // 10 列 x 8 行拼豆图（R=复古街区路, S=原始沙土路, A=城市柏油路 + 32 格闭环有向白线围栏）
    const std::array<std::string_view, 8> art = {
        "ARRRRRRRRA",
        "RSSRRRRSSR",
        "RSSSRRSSSR",
        "RSSSSSSSSR",
        "RRSSSSSSRR",
        "RRRSSSSRRR",
        "RRRRSSRRRR",
        "ARRRRRRRRA",
    };
    std::vector<bp::RoadCellPlanItem> items;
    std::map<std::pair<int, int>, std::string> expected_mat;
    std::map<std::pair<int, int>, std::pair<int, int>> expected_stamps;
    for (int row = 0; row < 8; ++row) {
        for (int col = 0; col < 10; ++col) {
            const char ch = art[static_cast<std::size_t>(row)][static_cast<std::size_t>(col)];
            const std::string mat_id = (ch == 'S') ? "tile-01-raw-sand"
                                                   : (ch == 'A' ? "tile-26-urban-asphalt" : "tile-21-retro-street");
            const std::string mat_zh = (ch == 'S') ? "原始沙土路"
                                                   : (ch == 'A' ? "城市柏油路" : "复古街区路");
            std::string stamp_id;
            if (row == 0 && col == 0) stamp_id = "corner_se";
            else if (row == 0 && col == 9) stamp_id = "corner_sw";
            else if (row == 7 && col == 0) stamp_id = "corner_ne";
            else if (row == 7 && col == 9) stamp_id = "corner_nw";
            else if (row == 0 || row == 7) stamp_id = "line_h";
            else if (col == 0 || col == 9) stamp_id = "line_v";

            const int gx = 450 + col;
            const int gz = 285 - row;
            items.push_back({{gx, gz}, 1, mat_id, "", stamp_id, "pb"});
            // 包围盒中心: gx in [450..459]->454, gz in [278..285]->281
            expected_mat[{gx - 454, -(gz - 281)}] = mat_zh;
            if (!stamp_id.empty()) {
                const auto m = bp::resolve_white_line_stamp_slot(stamp_id);
                expected_stamps[{gx - 454, -(gz - 281)}] = {m->slot_index, m->rotations};
            }
        }
    }

    bp::BlueprintBuildResult b0{};
    b0.pack_id = "perler_heart_10x8";
    b0.blueprint_id = "perler_heart_10x8";
    b0.revision = 1;
    b0.road_plan = bp::compile_road_build_plan(items);

    bp::BlueprintBuildConfig cfg{};
    cfg.execution_mode = bp::BlueprintExecutionMode::VerifiedBatch;
    cfg.batch_limit = 10;
    cfg.max_cells_per_session = 200;
    cfg.overrides_dir = tmp.path / "overrides";

    const auto r = bp::run_blueprint_live_construction(ctx, cfg, b0);
    if (!r.ok || r.verified_cells != 80u || env.paved_cells.size() != 80u || env.paved_cells != expected_mat || env.stamped_cells != expected_stamps) {
        std::cerr << "[DIAG perler] ok=" << r.ok << " code=" << r.stop_code
                  << " verified=" << r.verified_cells << " blocked=" << r.blocked_cells
                  << " paved=" << env.paved_cells.size() << " stamped=" << env.stamped_cells.size()
                  << " pans=" << r.camera_pans << " hijack=" << env.left_joystick_hijack_clicks
                  << " resnaps=" << r.grid_phase_resnaps
                  << " vx=" << r.calibration.pan_px_per_sec_x << " vy=" << r.calibration.pan_px_per_sec_y << "\n";
        for (const auto& [k, v] : expected_stamps) {
            auto it = env.stamped_cells.find(k);
            if (it == env.stamped_cells.end() || it->second != v) {
                std::cerr << "  ST_MISS (" << k.first << "," << k.second << ") exp=(" << v.first << "," << v.second
                          << ") got=" << (it == env.stamped_cells.end() ? "<none>" : (std::to_string(it->second.first) + "," + std::to_string(it->second.second))) << "\n";
            }
        }
        for (const auto& [k, v] : env.stamped_cells) {
            if (expected_stamps.find(k) == expected_stamps.end()) {
                std::cerr << "  ST_EXTRA (" << k.first << "," << k.second << ") got=(" << v.first << "," << v.second << ")\n";
            }
        }
        for (const auto& [k, v] : expected_mat) {
            auto it = env.paved_cells.find(k);
            if (it == env.paved_cells.end() || it->second != v) {
                std::cerr << "  MISS (" << k.first << "," << k.second << ") exp=" << v
                          << " got=" << (it == env.paved_cells.end() ? "<none>" : it->second) << "\n";
            }
        }
        for (const auto& [k, v] : env.paved_cells) {
            if (expected_mat.find(k) == expected_mat.end()) {
                std::cerr << "  EXTRA (" << k.first << "," << k.second << ") got=" << v << "\n";
            }
        }
    }
    CHECK(r.ok);
    CHECK(r.calibration.has_homography);
    CHECK(r.calibration.pan_joystick_calibrated);
    CHECK(r.camera_pans >= 4u);
    CHECK(r.grid_phase_resnaps >= 1u);
    CHECK(r.verified_cells == 80u);
    CHECK(r.blocked_cells == 0u);
    CHECK(r.stamped_cells == 32u);
    CHECK(!env.in_stamp_subtab);
    CHECK(!env.in_stamp_greenfield);
    CHECK(env.paved_cells.size() == 80u);
    CHECK(env.paved_cells == expected_mat); // 80/80 每一格坐标与材质 100% 精确一致，零错格零残砖！
    CHECK(env.stamped_cells.size() == 32u);
    CHECK(env.stamped_cells == expected_stamps); // 32/32 每一格有向白线槽位与旋转角 100% 精确一致，零空地误印！
    CHECK(env.stamp_wrong_brush_count == 0);     // Shift-Left：切入印花前必已切回 1 格笔刷，严禁 3x3 九宫格错印！
    CHECK(env.left_joystick_hijack_clicks == 0); // Shift-Left：严禁任何点击落入左摇杆隐藏触控区！
    CHECK(env.brush_size == 1);
}

void test_bare_snow_dropped_commit_never_false_verified() {
    ScopedTempDir tmp("anti_snow_fp");
    FakeMobileRoadEnv env;
    env.drop_pave_commits = true; // 模拟落砖失败（地面保持裸雪地），严禁被 cursor_cleared_mad 伪判 VERIFIED！
    DummyClock clock;
    petit::TouchGuard guard(env, petit::capability_for_backend(petit::BackendMode::Root), &clock);
    petit::CoordMapper mapper(1280, 720);

    petit::TaskContext ctx{};
    ctx.frames = &env;
    ctx.touch = &guard;
    ctx.ocr = &env;
    ctx.clock = &clock;
    ctx.mapper = &mapper;

    bp::BlueprintBuildResult b0{};
    b0.pack_id = "anti_snow_fp";
    b0.blueprint_id = "anti_snow_fp";
    b0.revision = 1;
    b0.road_plan = bp::compile_road_build_plan({
        {{400, 200}, 1, "tile-01-raw-sand", "sand", "", "t0"},
    });

    bp::BlueprintBuildConfig cfg{};
    cfg.execution_mode = bp::BlueprintExecutionMode::VerifiedBatch;
    cfg.batch_limit = 5;
    cfg.overrides_dir = tmp.path / "overrides";

    const auto r = bp::run_blueprint_live_construction(ctx, cfg, b0);
    CHECK(!r.ok);
    CHECK(r.verified_cells == 0u);
    CHECK(r.blocked_cells == 1u);
}

void test_ortho_mosaic_slam_recovers_from_severe_pan_speed_error() {
    // Shift-Left 回归测试：故意注入严重错误的缓存摇杆速度（缓存 140px/s，真实 346px/s -> 偏差 +147%！）
    // 并把初始镜头大幅偏置到东侧 3 格以外（复现 MuMu n3 跨多视口反复 X/Y 移镜场景），
    // 验证单应正射追踪 + 全局世界马赛克闭环仍可 80/80 全拼豆 + 32/32 白线零错格零撕裂！
    ScopedTempDir tmp("slam_speed_err");
    const fs::path bp_dir = tmp.path / "overrides" / "blueprints";
    std::error_code ec;
    fs::create_directories(bp_dir, ec);
    {
        std::ofstream ofs(bp_dir / "pan_joystick_calib.json", std::ios::binary | std::ios::trunc);
        ofs << R"({"schemaVersion":2,"panPxPerSecX":140.0,"panPxPerSecY":120.0,"panBiasPxX":0.0,"panBiasPxY":0.0})";
    }

    FakeMobileRoadEnv env;
    env.pan_speed_scale = 1.65; // 真实移速比默认快 65%，比错误缓存快 2.47 倍！
    env.cam_shift_x = -228;     // 初始画面偏东 3 格，强迫执行多次跨视口往返 X/Y 移镜
    DummyClock clock;
    env.sim_clock = &clock;
    petit::TouchGuard guard(env, petit::capability_for_backend(petit::BackendMode::Root), &clock);
    petit::CoordMapper mapper(1280, 720);

    const auto prev_log_level = petit::common::runtime_log_level();
    petit::common::set_runtime_log_level(petit::common::LogLevel::Debug);
    petit::TaskContext ctx{};
    ctx.frames = &env;
    ctx.touch = &guard;
    ctx.ocr = &env;
    ctx.clock = &clock;
    ctx.mapper = &mapper;
    std::vector<std::string> pan_logs;
    ctx.log = [&](std::string_view s) {
        if (s.find("[BP_PAN]") != std::string_view::npos || s.find("[BP_SLAM]") != std::string_view::npos) {
            pan_logs.emplace_back(s);
        }
    };

    const std::array<std::string_view, 8> art = {
        "ARRRRRRRRA",
        "RSSRRRRSSR",
        "RSSSRRSSSR",
        "RSSSSSSSSR",
        "RRSSSSSSRR",
        "RRRSSSSRRR",
        "RRRRSSRRRR",
        "ARRRRRRRRA",
    };
    std::vector<bp::RoadCellPlanItem> items;
    std::map<std::pair<int, int>, std::string> expected_mat;
    std::map<std::pair<int, int>, std::pair<int, int>> expected_stamps;
    for (int row = 0; row < 8; ++row) {
        for (int col = 0; col < 10; ++col) {
            const char ch = art[static_cast<std::size_t>(row)][static_cast<std::size_t>(col)];
            const std::string mat_id = (ch == 'S') ? "tile-01-raw-sand"
                                                   : (ch == 'A' ? "tile-26-urban-asphalt" : "tile-21-retro-street");
            const std::string mat_zh = (ch == 'S') ? "原始沙土路"
                                                   : (ch == 'A' ? "城市柏油路" : "复古街区路");
            std::string stamp_id;
            if (row == 0 && col == 0) stamp_id = "corner_se";
            else if (row == 0 && col == 9) stamp_id = "corner_sw";
            else if (row == 7 && col == 0) stamp_id = "corner_ne";
            else if (row == 7 && col == 9) stamp_id = "corner_nw";
            else if (row == 0 || row == 7) stamp_id = "line_h";
            else if (col == 0 || col == 9) stamp_id = "line_v";

            const int gx = 412 + col;
            const int gz = 271 - row;
            items.push_back({{gx, gz}, 1, mat_id, "", stamp_id, "pb_slam"});
            // 注意初始镜头偏东 3 格（cam_shift_x=-228），calibrate_viewport 锚定 (590,270) = env 列 +3 对应中心 (416,267)
            expected_mat[{gx - 416 + 3, -(gz - 267)}] = mat_zh;
            if (!stamp_id.empty()) {
                const auto m = bp::resolve_white_line_stamp_slot(stamp_id);
                expected_stamps[{gx - 416 + 3, -(gz - 267)}] = {m->slot_index, m->rotations};
            }
        }
    }

    bp::BlueprintBuildResult b0{};
    b0.pack_id = "perler_slam_err";
    b0.blueprint_id = "perler_slam_err";
    b0.revision = 1;
    b0.road_plan = bp::compile_road_build_plan(items);

    bp::BlueprintBuildConfig cfg{};
    cfg.execution_mode = bp::BlueprintExecutionMode::VerifiedBatch;
    cfg.batch_limit = 10;
    cfg.max_cells_per_session = 200;
    cfg.overrides_dir = tmp.path / "overrides";

    const auto r = bp::run_blueprint_live_construction(ctx, cfg, b0);
    petit::common::set_runtime_log_level(prev_log_level);
    if (!r.ok || r.verified_cells != 80u || env.paved_cells != expected_mat || env.stamped_cells != expected_stamps) {
        std::cerr << "[DIAG slam_err] ok=" << r.ok << " code=" << r.stop_code
                  << " verified=" << r.verified_cells << " blocked=" << r.blocked_cells
                  << " paved=" << env.paved_cells.size() << " stamped=" << env.stamped_cells.size()
                  << " pans=" << r.camera_pans << " closures=" << r.mosaic_loop_closures
                  << " resnaps=" << r.grid_phase_resnaps << "\n";
        for (const auto& l : pan_logs) std::cerr << "  " << l << "\n";
        for (const auto& [k, v] : expected_mat) {
            auto it = env.paved_cells.find(k);
            if (it == env.paved_cells.end() || it->second != v) {
                std::cerr << "  MISS (" << k.first << "," << k.second << ") exp=" << v
                          << " got=" << (it == env.paved_cells.end() ? "<none>" : it->second) << "\n";
            }
        }
        for (const auto& [k, v] : env.paved_cells) {
            if (expected_mat.find(k) == expected_mat.end()) {
                std::cerr << "  EXTRA (" << k.first << "," << k.second << ") got=" << v << "\n";
            }
        }
    }
    CHECK(r.ok);
    CHECK(r.camera_pans >= 4u);
    CHECK(r.mosaic_loop_closures >= 2u);
    CHECK(r.verified_cells == 80u);
    CHECK(r.blocked_cells == 0u);
    CHECK(r.stamped_cells == 32u);
    CHECK(env.paved_cells == expected_mat);
    CHECK(env.stamped_cells == expected_stamps);
    CHECK(env.stamp_wrong_brush_count == 0);
    CHECK(env.left_joystick_hijack_clicks == 0);
    CHECK(env.brush_size == 1);
}

void test_dropped_pan_touch_zero_motion_never_hallucinates_drift() {
    // Shift-Left 回归测试：复现 MuMu 实机偶发摇杆丢触控（每第 3 次移镜画面 0 位移）
    // 与切「印花」子页签瞬时 DispatchInputMessage ret=-1，验证零位移绝不叠加假位移且自动重试保底 80/80 + 32/32！
    ScopedTempDir tmp("zero_motion_guard");
    FakeMobileRoadEnv env;
    env.drop_every_nth_pan = 3;
    env.fail_stamp_subtab_clicks_remaining = 1;
    DummyClock clock;
    env.sim_clock = &clock;
    petit::TouchGuard guard(env, petit::capability_for_backend(petit::BackendMode::Root), &clock);
    petit::CoordMapper mapper(1280, 720);

    petit::TaskContext ctx{};
    ctx.frames = &env;
    ctx.touch = &guard;
    ctx.ocr = &env;
    ctx.clock = &clock;
    ctx.mapper = &mapper;

    const std::array<std::string_view, 8> art = {
        "BBBBBBBBBB",
        "BBVVBBVVBB",
        "BVVVVVVVVB",
        "BVVVVVVVVB",
        "BBVVVVVVBB",
        "BBBVVVVBBB",
        "BBBBVVBBBB",
        "BBBBBBBBBB",
    };
    std::vector<bp::RoadCellPlanItem> items;
    std::map<std::pair<int, int>, std::string> expected_mat;
    std::map<std::pair<int, int>, std::pair<int, int>> expected_stamps;
    for (int row = 0; row < 8; ++row) {
        for (int col = 0; col < 10; ++col) {
            const bool is_v = art[static_cast<std::size_t>(row)][static_cast<std::size_t>(col)] == 'V';
            const std::string mat_id = is_v ? "tile-21-retro-street" : "tile-01-raw-sand";
            const std::string mat_zh = is_v ? "复古街区路" : "原始沙土路";
            std::string stamp_id;
            if (row == 0 && col == 0) stamp_id = "corner_se";
            else if (row == 0 && col == 9) stamp_id = "corner_sw";
            else if (row == 7 && col == 0) stamp_id = "corner_ne";
            else if (row == 7 && col == 9) stamp_id = "corner_nw";
            else if (row == 0 || row == 7) stamp_id = "line_h";
            else if (col == 0 || col == 9) stamp_id = "line_v";

            const int gx = 412 + col;
            const int gz = 271 - row;
            items.push_back({{gx, gz}, 1, mat_id, "", stamp_id, "zm"});
            expected_mat[{gx - 416, -(gz - 267)}] = mat_zh;
            if (!stamp_id.empty()) {
                const auto m = bp::resolve_white_line_stamp_slot(stamp_id);
                expected_stamps[{gx - 416, -(gz - 267)}] = {m->slot_index, m->rotations};
            }
        }
    }

    bp::BlueprintBuildResult b0{};
    b0.pack_id = "perler_zero_motion";
    b0.blueprint_id = "perler_zero_motion";
    b0.revision = 1;
    b0.road_plan = bp::compile_road_build_plan(items);

    bp::BlueprintBuildConfig cfg{};
    cfg.execution_mode = bp::BlueprintExecutionMode::VerifiedBatch;
    cfg.batch_limit = 10;
    cfg.max_cells_per_session = 200;
    cfg.overrides_dir = tmp.path / "overrides";

    const auto r = bp::run_blueprint_live_construction(ctx, cfg, b0);
    if (env.stamped_cells != expected_stamps) {
        std::cerr << "[DIAG zm] ver=" << r.verified_cells << " st=" << r.stamped_cells
                  << " env_st=" << env.stamped_cells.size() << " pans=" << r.camera_pans
                  << " closures=" << r.mosaic_loop_closures << "\n";
        for (const auto& [k, v] : expected_stamps) {
            auto it = env.stamped_cells.find(k);
            if (it == env.stamped_cells.end() || it->second != v) {
                std::cerr << "  ST_MISS (" << k.first << "," << k.second << ") exp=(" << v.first << "," << v.second
                          << ") got=" << (it == env.stamped_cells.end() ? "<none>" : (std::to_string(it->second.first)+","+std::to_string(it->second.second))) << "\n";
            }
        }
        for (const auto& [k, v] : env.stamped_cells) {
            if (expected_stamps.find(k) == expected_stamps.end()) {
                std::cerr << "  ST_EXTRA (" << k.first << "," << k.second << ")\n";
            }
        }
    }
    CHECK(r.ok);
    CHECK(r.verified_cells == 80u);
    CHECK(r.blocked_cells == 0u);
    CHECK(r.stamped_cells == 32u);
    CHECK(r.saved_in_game);
    CHECK(env.paved_cells == expected_mat);
    CHECK(env.stamped_cells == expected_stamps);
    CHECK(env.stamp_wrong_brush_count == 0);
    CHECK(env.left_joystick_hijack_clicks == 0);
    CHECK(env.brush_size == 1);
}

void test_left_joystick_exclusion_and_ortho_zero_motion_dominant() {
    // 1. 静态几何防线：安全视口、1x1/3x3 落点安全区与备用停泊点必须彻底远离 MuMu 左摇杆隐藏触控区 (x<=295, y>=210)
    const bp::MobileRoadUiSpec ui{};
    CHECK(ui.safe_viewport.x >= 300);
    CHECK(ui.neutral_park_alt_pt.x >= 300 || ui.neutral_park_alt_pt.y < 200);
    bp::RoadViewportCalibration calib{};
    calib.cell_w_px = 73.0;
    calib.cell_h_px = 62.0;
    const petit::Rect safe1 = calib.safe_rect_for_brush(ui.safe_viewport, 1, 16);
    const petit::Rect safe3 = calib.safe_rect_for_brush(ui.safe_viewport, 3, 4);
    CHECK(safe1.x >= 350);
    CHECK(safe1.x + safe1.w <= 885);
    CHECK(safe3.x >= 410);
    CHECK(safe3.x + safe3.w <= 825);

    // 2. 全图正射零位移主峰拦截：复现 MuMu p473 L065 与 p447_v2 L051/L061/L071 四次漏触真例
    CHECK(bp::is_ortho_zero_motion_dominant(-0.00, 0.007, 0.757, 0.647)); // p473 L065
    CHECK(bp::is_ortho_zero_motion_dominant(-0.00, -0.00, 0.751, 0.526)); // p447_v2 L051
    CHECK(bp::is_ortho_zero_motion_dominant(-0.01, 0.010, 0.725, 0.594)); // p447_v2 L061
    CHECK(bp::is_ortho_zero_motion_dominant(-0.00, -0.01, 0.620, 0.500)); // p447_v2 L071
    // 真移镜与周期低 margin 假零峰绝不误拦
    CHECK(!bp::is_ortho_zero_motion_dominant(1.20, 0.00, 0.90, 0.45));
    CHECK(!bp::is_ortho_zero_motion_dominant(0.00, 0.00, 0.75, 0.71));
    CHECK(!bp::is_ortho_zero_motion_dominant(0.00, 0.00, 0.52, 0.30));

    // 3. Shift-Left 端到端回归：复现 MuMu 实机「路面单击即落砖」物理特性，
    // 验证标定撤回 + 零地面触控清绿框 + 零中心回锚在 10x8 双色拼豆心形 + 32 格白线中做到 0 框外杂砖、0 异色覆盖！
    ScopedTempDir tmp("single_tap_pave_exact");
    FakeMobileRoadEnv env;
    env.single_tap_paves_immediately = true;
    DummyClock clock;
    env.sim_clock = &clock;
    petit::TouchGuard guard(env, petit::capability_for_backend(petit::BackendMode::Root), &clock);
    petit::CoordMapper mapper(1280, 720);

    petit::TaskContext ctx{};
    ctx.frames = &env;
    ctx.touch = &guard;
    ctx.ocr = &env;
    ctx.clock = &clock;
    ctx.mapper = &mapper;

    const std::array<std::string_view, 8> art = {
        "BBBBBBBBBB",
        "BBVVBBVVBB",
        "BVVVVVVVVB",
        "BVVVVVVVVB",
        "BBVVVVVVBB",
        "BBBVVVVBBB",
        "BBBBVVBBBB",
        "BBBBBBBBBB",
    };
    std::vector<bp::RoadCellPlanItem> items;
    std::map<std::pair<int, int>, std::string> expected_mat;
    std::map<std::pair<int, int>, std::pair<int, int>> expected_stamps;
    for (int row = 0; row < 8; ++row) {
        for (int col = 0; col < 10; ++col) {
            const bool is_v = art[static_cast<std::size_t>(row)][static_cast<std::size_t>(col)] == 'V';
            const std::string mat_id = is_v ? "tile-21-retro-street" : "tile-01-raw-sand";
            const std::string mat_zh = is_v ? "复古街区路" : "原始沙土路";
            std::string stamp_id;
            if (row == 0 && col == 0) stamp_id = "corner_se";
            else if (row == 0 && col == 9) stamp_id = "corner_sw";
            else if (row == 7 && col == 0) stamp_id = "corner_ne";
            else if (row == 7 && col == 9) stamp_id = "corner_nw";
            else if (row == 0 || row == 7) stamp_id = "line_h";
            else if (col == 0 || col == 9) stamp_id = "line_v";
            const int gx = 444 + col;
            const int gz = 242 - row;
            items.push_back({{gx, gz}, 1, mat_id, "", stamp_id, "st"});
            expected_mat[{gx - 448, -(gz - 238)}] = mat_zh;
            if (!stamp_id.empty()) {
                const auto m = bp::resolve_white_line_stamp_slot(stamp_id);
                expected_stamps[{gx - 448, -(gz - 238)}] = {m->slot_index, m->rotations};
            }
        }
    }
    bp::BlueprintBuildResult b0{};
    b0.pack_id = "single_tap_p448";
    b0.blueprint_id = "single_tap_p448";
    b0.revision = 1;
    b0.road_plan = bp::compile_road_build_plan(items);

    bp::BlueprintBuildConfig cfg{};
    cfg.execution_mode = bp::BlueprintExecutionMode::VerifiedBatch;
    cfg.batch_limit = 10;
    cfg.max_cells_per_session = 200;
    cfg.overrides_dir = tmp.path / "overrides";

    const auto r = bp::run_blueprint_live_construction(ctx, cfg, b0);
    CHECK(r.ok);
    CHECK(r.verified_cells == 80u);
    CHECK(r.blocked_cells == 0u);
    CHECK(r.stamped_cells == 32u);
    CHECK(env.undo_clicks >= 1); // 标定试铺砖必被撤回
    CHECK(env.left_joystick_hijack_clicks == 0);
    CHECK(env.paved_cells.size() == 80u);      // 0 框外杂砖！
    CHECK(env.paved_cells == expected_mat);    // 0 异色覆盖（80/80 100% 精确）！
    CHECK(env.stamped_cells == expected_stamps); // 32/32 闭环白线 100% 精确！

    // 4. 大图完工在角点（距蓝图中心 >3.5 格）后原地一键换材重铺：
    // 必须直接复用 live_viewport_anchor.json（不触发退回主世界 M 图寻路），精准覆写中心 4x2 格且 0 漂移！
    {
        // 手动写入距中心 (448,238) 为 hypot(-2, +3) = 3.61 格的完工角点锚点（复现 p460 完工态）
        const fs::path bp_dir = tmp.path / "overrides" / "blueprints";
        std::error_code ec;
        fs::create_directories(bp_dir, ec);
        {
            const auto now_ms = std::chrono::duration_cast<std::chrono::milliseconds>(
                std::chrono::system_clock::now().time_since_epoch()).count();
            std::ofstream ofs(bp_dir / "live_viewport_anchor.json", std::ios::binary | std::ios::trunc);
            ofs << R"({"schemaVersion":1,"gx":446,"gz":241,"islandId":"test_island","updatedAtMs":)" << now_ms << "}\n";
        }
        // 将模拟镜头移动到使 (446,241) [col=-2, row=-3] 恰好位于 (640,270)（与 save_viewport_anchor_cache 采样点一致）：
        // 590 + cam_shift_x + (-2)*76 = 640 => cam_shift_x = 202；270 + cam_shift_y + (-3)*60 = 270 => cam_shift_y = 180
        env.cam_shift_x = 202;
        env.cam_shift_y = 180;
        env.cursor = {-1, -1};
        // 将中心 4x2 (row 2..3, col 3..6 -> gx 447..450, gz 240..239) 的 V 一键替换为 B
        std::vector<bp::RoadCellPlanItem> rep_items = items;
        std::map<std::pair<int, int>, std::string> rep_expected_mat = expected_mat;
        for (auto& it : rep_items) {
            if (it.cell.gx >= 447 && it.cell.gx <= 450 && it.cell.gz >= 239 && it.cell.gz <= 240) {
                it.material_id = "tile-01-raw-sand";
                rep_expected_mat[{it.cell.gx - 448, -(it.cell.gz - 238)}] = "原始沙土路";
            }
        }
        bp::BlueprintBuildResult b2 = b0;
        b2.revision = 2;
        b2.road_plan = bp::compile_road_build_plan(rep_items);

        bp::BlueprintBuildConfig cfg2 = cfg;
        cfg2.navigate_to_target = true;
        cfg2.require_map_navigation = true; // 若未复用锚点则会因无缓存地图立刻 fail-closed 报错！
        cfg2.island_id = "test_island";

        const auto r2 = bp::run_blueprint_live_construction(ctx, cfg2, b2);
        CHECK(r2.ok);
        CHECK(r2.navigated_to_target);
        CHECK(r2.verified_cells == 80u);
        CHECK(r2.blocked_cells == 0u);
        CHECK(r2.stamped_cells == 32u);
        CHECK(env.paved_cells.size() == 80u);
        CHECK(env.paved_cells == rep_expected_mat); // 中心 4x2 精准换材且全图 0 漂移！
        CHECK(env.stamped_cells == expected_stamps);
    }
}

void test_slam_large_jump_rejects_low_margin_bypass() {
    // 复现 MuMu f424 Pan 1 误跳案例：r1=0.914 vs r2=0.856（margin=0.058），大跳变 1.736 格严禁放行。
    CHECK(!bp::is_valid_mosaic_slam_match(1.736, 0.914, 0.856, false));
    CHECK(!bp::is_valid_mosaic_slam_match(1.736, 0.914, 0.856, true));
    // 即使 r1=0.95，大跳变 margin=0.11 < 0.14 仍不得走相对残差旁路。
    CHECK(!bp::is_valid_mosaic_slam_match(0.85, 0.95, 0.84, false));
    CHECK(!bp::is_valid_mosaic_slam_match(0.85, 0.95, 0.81, true));
    // 真峰大跳变（宽间隔明确分离）必须放行，确保严重速度漂移仍能被 SLAM 闭环拉回。
    CHECK(bp::is_valid_mosaic_slam_match(1.35, 0.92, 0.65, false));
    CHECK(bp::is_valid_mosaic_slam_match(1.35, 0.94, 0.72, true));
    // 小残差（<=0.55 格）在高相关区仍支持精细亚格收敛。
    CHECK(bp::is_valid_mosaic_slam_match(0.22, 0.96, 0.935, true));
    CHECK(bp::is_valid_mosaic_slam_match(0.30, 0.72, 0.60, false));
    CHECK(!bp::is_valid_mosaic_slam_match(0.30, 0.72, 0.68, false));
}

void test_probe_road_preview_box_ignores_nearby_green_foliage() {
    // 复现花田场景：76x60 绿框右侧 16px 处有一丛明亮绿花茎（30x42），连通域过滤必须隔离花丛，
    // 绝不可把 76x60 预览框拉胖成 100+ px 污染单应标定！
    petit::Image img(1280, 720, 3);
    fill_rect_bgr(img, {0, 0, 1280, 720}, 235, 222, 210);
    // 目标 76x60 绿色预览框，中心 (640, 270) -> x=[602..677], y=[240..299]
    draw_border_bgr(img, {602, 240, 76, 60}, 6, 85, 238, 120);
    // 右侧紧邻但不连通的绿花丛，x=[694..723], y=[248..289]（若不做连通域会拉宽至 122px！）
    fill_rect_bgr(img, {694, 248, 30, 42}, 70, 210, 115);

    const auto probe = bp::probe_road_preview_box(img.view(), petit::Point{640, 270}, 120, 95);
    CHECK(probe.found);
    CHECK(!probe.blocked);
    CHECK(std::abs(probe.bbox.w - 76) <= 2);
    CHECK(std::abs(probe.bbox.h - 60) <= 2);
    CHECK(std::abs(probe.center.x - 640) <= 2);
    CHECK(std::abs(probe.center.y - 270) <= 2);

    // 晴天绿草地回归（复现 MuMu 06:00 跨日切晴天后 rev2 1 秒标定失败）：
    // 纯绿草地 BGR=(105, 180, 128) [HSV=(42, 106, 180)] 在无绿框时绝不可触发 probe_road_preview_box 假阳性！
    petit::Image grass_img(1280, 720, 3);
    fill_rect_bgr(grass_img, {0, 0, 1280, 720}, 105, 180, 128);
    const auto grass_probe = bp::probe_road_preview_box(grass_img.view(), petit::Point{640, 270}, 55, 45);
    CHECK(!grass_probe.found);
    CHECK(!grass_probe.blocked);
}

void test_four_layer_mini_fishing_pond_elevation_water_road_stamps() {
    // 四层 3D 迷你白线钓鱼池全流程 Shift-Left 回归测试：
    // 同时开启真实 3D 视差 (-40px/层) + 3D 射线前景遮挡 + UBLK 双格网 (-0.5,-0.5 顶点偏移 & 路面四角平顶强约束)！
    // 真实双格网几何（与 MuMu 实机和 UBLK 100% 同构）：
    // - 1层池底路面 2x2：gx=460..461, gz=250..251 -> 支撑 1层 F6 顶点 3x3：vx=460..462, vz=250..252
    // - 3层围堰路面（1 格宽闭合环，16 格）：gx=458..463, gz=248..253 的外框 -> 支撑 3层 F6 顶点须为 2 顶点厚！
    //   即外边界 vx=458..464, vz=248..254，扣掉内孔 vx=460..462, vz=250..252（共 49 - 9 = 40 个 3层 顶点！）
    // - 外环 2层护城河顶点：vx=457/465 或 vz=247/255（36 格，其中东北角 (465,255) 为 3层 瀑布顶点！）
    ScopedTempDir tmp("mini_pond_4layer");
    FakeMobileRoadEnv env;
    env.single_tap_paves_immediately = true;
    env.simulate_elevation_parallax = true;
    env.simulate_3d_raycast_occlusion = true;
    env.simulate_dual_vertex_cell_grid = true;
    env.delay_every_nth_pan = 4; // 同时注入 MuMu v4 #40 同款帧缓冲延迟移镜，验证零丢步、零东偏！
    env.baseline_level = 2;
    env.slot_names = {"原始沙土路", "复古街区路", "绿色棋格路", "耕种土路"};

    DummyClock clk;
    env.sim_clock = &clk;
    petit::TouchGuard guard(env, petit::capability_for_backend(petit::BackendMode::Root), &clk);
    petit::CoordMapper mapper(1280, 720);
    petit::TaskContext ctx{};
    ctx.frames = &env;
    ctx.touch = &guard;
    ctx.ocr = &env;
    ctx.clock = &clk;
    ctx.mapper = &mapper;

    std::vector<bp::TerrainCellPlanItem> elev_items;
    std::vector<bp::WaterCellPlanItem> water_items;
    std::vector<bp::RoadCellPlanItem> road_items;
    // 1) F6/F7 顶点层 (vx=457..465, vz=247..255)
    for (int vz = 247; vz <= 255; ++vz) {
        for (int vx = 457; vx <= 465; ++vx) {
            const bool outer_moat = (vx == 457 || vx == 465 || vz == 247 || vz == 255);
            const bool inner_basin_v = (vx >= 460 && vx <= 462 && vz >= 250 && vz <= 252);
            if (outer_moat) {
                if (vx == 465 && vz == 255) {
                    elev_items.push_back(bp::TerrainCellPlanItem{bp::WorldCell{vx, vz}, 3, 2, "waterfall_tier"});
                    water_items.push_back(bp::WaterCellPlanItem{bp::WorldCell{vx, vz}, 3, true, "waterfall_moat"});
                } else {
                    water_items.push_back(bp::WaterCellPlanItem{bp::WorldCell{vx, vz}, 2, true, "moat"});
                }
            } else if (inner_basin_v) {
                elev_items.push_back(bp::TerrainCellPlanItem{bp::WorldCell{vx, vz}, 1, 2, "basin"});
            } else {
                // 2-顶点厚 3层 围堰支撑全部 4 角！
                elev_items.push_back(bp::TerrainCellPlanItem{bp::WorldCell{vx, vz}, 3, 2, "rim"});
            }
        }
    }
    // 2) F8/F11 路面与白线印花格
    for (int gz = 250; gz <= 251; ++gz) {
        for (int gx = 460; gx <= 461; ++gx) {
            road_items.push_back(bp::RoadCellPlanItem{bp::WorldCell{gx, gz}, 1, "tile-09-green-checker", "green", "", "basin_road"});
        }
    }
    for (int gz = 248; gz <= 253; ++gz) {
        for (int gx = 458; gx <= 463; ++gx) {
            const bool on_rim = (gx == 458 || gx == 463 || gz == 248 || gz == 253);
            if (!on_rim) continue;
            std::string st = "line_v";
            if (gx == 458 && gz == 253) st = "corner_se";
            else if (gx == 463 && gz == 253) st = "corner_sw";
            else if (gx == 463 && gz == 248) st = "corner_nw";
            else if (gx == 458 && gz == 248) st = "corner_ne";
            else if (gz == 253 || gz == 248) st = "line_h";
            road_items.push_back(bp::RoadCellPlanItem{bp::WorldCell{gx, gz}, 3, "tile-02-farm-soil", "earth", st, "rim_road"});
        }
    }

    bp::BlueprintBuildResult b0{};
    b0.pack_id = "mini_pond_4layer";
    b0.blueprint_id = "mini_pond_4layer";
    b0.revision = 1;
    b0.elevation_plan = bp::compile_elevation_build_plan(elev_items);
    b0.water_plan = bp::compile_water_build_plan(water_items);
    b0.road_plan = bp::compile_road_build_plan(road_items);

    bp::BlueprintBuildConfig cfg{};
    cfg.execution_mode = bp::BlueprintExecutionMode::VerifiedBatch;
    cfg.batch_limit = 10;
    cfg.max_cells_per_session = 300;
    cfg.navigate_to_target = false;
    cfg.overrides_dir = tmp.path;

    const auto res = bp::run_blueprint_live_construction(ctx, cfg, b0);
    CHECK(res.ok);
    CHECK(env.delayed_pans_injected >= 1);
    CHECK(res.elevation_steps_applied == 50u); // 9 basin + 40 rim + 1 waterfall
    CHECK(res.water_cells_applied == 32u);
    CHECK(res.verified_cells == 24u);          // 4 basin green-checker + 20 rim farm-soil
    CHECK(res.stamped_cells == 20u);           // 20 oriented white-line stamps on 3F rim
    CHECK(res.blocked_cells == 0u);
    CHECK(env.active_top_tab == 0); // 收尾自动切回「路面」
    CHECK(env.left_joystick_hijack_clicks == 0);
    CHECK(env.stamp_wrong_brush_count == 0);

    // 校验所有 F6/F7 顶点与 F8/F11 路面/白线在真实双格网 + 3D 射线遮挡下 100% 一比一精确零偏差！
    const int anchor_gx = 461;
    const int anchor_gz = 251;
    CHECK(env.water_cells.size() == 32u);
    CHECK(env.paved_cells.size() == 24u);
    CHECK(env.stamped_cells.size() == 20u);
    for (int vz = 247; vz <= 255; ++vz) {
        for (int vx = 457; vx <= 465; ++vx) {
            const auto cr = std::make_pair(vx - anchor_gx, anchor_gz - vz);
            const bool outer_moat = (vx == 457 || vx == 465 || vz == 247 || vz == 255);
            const bool inner_basin_v = (vx >= 460 && vx <= 462 && vz >= 250 && vz <= 252);
            if (outer_moat) {
                const int want_lvl = (vx == 465 && vz == 255) ? 3 : 2;
                CHECK(env.cell_level_at(cr) == want_lvl);
                CHECK(env.water_cells.count(cr) == 1u);
            } else if (inner_basin_v) {
                CHECK(env.cell_level_at(cr) == 1);
                CHECK(env.water_cells.count(cr) == 0u);
            } else {
                CHECK(env.cell_level_at(cr) == 3);
                CHECK(env.water_cells.count(cr) == 0u);
            }
        }
    }
    for (int gz = 248; gz <= 253; ++gz) {
        for (int gx = 458; gx <= 463; ++gx) {
            const auto cr = std::make_pair(gx - anchor_gx, anchor_gz - gz);
            const bool on_rim = (gx == 458 || gx == 463 || gz == 248 || gz == 253);
            const bool on_basin = (gx >= 460 && gx <= 461 && gz >= 250 && gz <= 251);
            if (on_rim) {
                CHECK(env.paved_cells.count(cr) == 1u && env.paved_cells.at(cr) == "耕种土路");
                CHECK(env.stamped_cells.count(cr) == 1u);
            } else if (on_basin) {
                CHECK(env.paved_cells.count(cr) == 1u && env.paved_cells.at(cr) == "绿色棋格路");
                CHECK(env.stamped_cells.count(cr) == 0u);
            } else {
                CHECK(env.paved_cells.count(cr) == 0u);
            }
        }
    }
    // 实时地图缓存 OpenArea.bin 4x4 单顶点差集精确标定回归（MuMu 实测单点抬升 (421,271) 移除了 [419..422]x[269..272]）
    std::vector<bp::WorldCell> before_oa;
    std::vector<bp::WorldCell> after_oa;
    for (int z = 265; z <= 276; ++z) {
        for (int x = 415; x <= 426; ++x) {
            before_oa.push_back(bp::WorldCell{x, z});
            if (!(x >= 419 && x <= 422 && z >= 269 && z <= 272)) {
                after_oa.push_back(bp::WorldCell{x, z});
            }
        }
    }
    const auto probed = bp::resolve_single_vertex_probe_from_open_area_diff(before_oa, after_oa);
    CHECK(probed.has_value() && probed->gx == 421 && probed->gz == 271);
    CHECK(!bp::resolve_single_vertex_probe_from_open_area_diff(before_oa, before_oa).has_value());

    // 回归：岛上同时有巡游 NPC 在 20 格外移出 3x3 OpenArea 孔洞时，连通域过滤仍精准锁定探针顶点 (421,271)！
    std::vector<bp::WorldCell> before_oa_npc = before_oa;
    std::vector<bp::WorldCell> after_oa_npc = after_oa;
    for (int z = 238; z <= 242; ++z) {
        for (int x = 431; x <= 435; ++x) {
            before_oa_npc.push_back(bp::WorldCell{x, z});
            if (!(x >= 432 && x <= 434 && z >= 239 && z <= 241)) {
                after_oa_npc.push_back(bp::WorldCell{x, z});
            }
        }
    }
    const auto probed_npc =
        bp::resolve_single_vertex_probe_from_open_area_diff(before_oa_npc, after_oa_npc, bp::WorldCell{422, 270});
    CHECK(probed_npc.has_value() && probed_npc->gx == 421 && probed_npc->gz == 271);
    // 回归：全局免走路模式 (expected_near=nullopt) 仍严格排除 3x3 巡游 NPC 孔洞并唯一锁位 4x4 标识物！
    const auto probed_global = bp::resolve_single_vertex_probe_from_open_area_diff(before_oa_npc, after_oa_npc);
    CHECK(probed_global.has_value() && probed_global->gx == 421 && probed_global->gz == 271);
    // 回归：NVDB 3D 高度差/孔洞兜底锁位（崖边/坑底非 OpenArea 场景，0 NPC 噪声）
    std::vector<std::pair<bp::WorldCell, float>> nav_b, nav_a;
    for (int z = 260; z <= 270; ++z) {
        for (int x = 440; x <= 450; ++x) {
            nav_b.push_back({{x, z}, 0.6f});
            if (!(x >= 444 && x <= 445 && z >= 263 && z <= 264)) {
                nav_a.push_back({{x, z}, 0.6f});
            }
        }
    }
    const auto nvdb_v = bp::resolve_landmark_vertex_from_nvdb_diff(nav_b, nav_a);
    CHECK(nvdb_v.has_value() && nvdb_v->gx == 445 && nvdb_v->gz == 264);

    // 回归：当单顶点抬升在 NVDB 中改变奇数宽度 3x3 区域 [vx-1..vx+1] x [vz-1..vz+1] 时，
    // 必须返回精确中心 (431,271)，绝不能因无条件 +0.5 偏北 +1 格误判为 (432,272)！
    {
        std::vector<std::pair<bp::WorldCell, float>> nb3, na3;
        for (int z = 268; z <= 274; ++z) {
            for (int x = 428; x <= 434; ++x) {
                nb3.push_back({bp::WorldCell{x, z}, 0.6f});
                const bool raised = (x >= 430 && x <= 432 && z >= 270 && z <= 272);
                na3.push_back({bp::WorldCell{x, z}, raised ? 1.2f : 0.6f});
            }
        }
        const auto v3 = bp::resolve_landmark_vertex_from_nvdb_diff(nb3, na3);
        CHECK(v3.has_value() && v3->gx == 431 && v3->gz == 271);
    }

    // 回归：半完工 3D 蓝图几何中心紧贴凹坑/水域时，自动挑选包围盒内距中心最近的 5x5 满格平地标定点
    std::vector<bp::WorldCell> half_pond_oa;
    for (int z = 264; z <= 279; ++z) {
        for (int x = 430; x <= 460; ++x) {
            if (x >= 445 && z >= 272) half_pond_oa.push_back(bp::WorldCell{x, z});
        }
    }
    const auto staging = bp::choose_clean_staging_cell_from_open_area(
        bp::WorldCell{445, 271}, 430, 460, 264, 279, half_pond_oa);
    CHECK(staging.gx >= 447 && staging.gz >= 274);

    // 回归：半完工 3D 工程中，已下挖的 1 层池底虽仍在 OpenArea.bin 内，必须被 NVDB 基线层过滤掉，
    // 且物理标定物优先避开待施工格留出缓冲间距，绝不压毁已铺池底或在成品上留洞
    {
        std::vector<bp::WorldCell> full_oa;
        std::vector<std::pair<bp::WorldCell, float>> nvdb_h;
        std::vector<bp::WorldCell> build_cells;
        for (int z = 258; z <= 286; ++z) {
            for (int x = 428; x <= 462; ++x) {
                full_oa.push_back(bp::WorldCell{x, z});
                const bool in_1f_basin = (x >= 438 && x <= 452 && z >= 258 && z <= 272);
                nvdb_h.push_back({bp::WorldCell{x, z}, in_1f_basin ? 0.0f : 0.6f});
                if (z >= 264 && z <= 279 && x >= 430 && x <= 460 && !in_1f_basin) {
                    build_cells.push_back(bp::WorldCell{x, z});
                }
            }
        }
        const auto safe_st = bp::choose_clean_staging_cell_from_open_area(
            bp::WorldCell{445, 271}, 430, 460, 264, 279, full_oa, nvdb_h, 2, build_cells);
        // 绝不能落在 1 层池底 (438..452, 258..272)，也不能与待施工格重合！
        const bool hit_1f_basin =
            (safe_st.gx >= 438 && safe_st.gx <= 452 && safe_st.gz >= 258 && safe_st.gz <= 272);
        CHECK(!hit_1f_basin);
        bool hit_build = false;
        for (const auto& bc : build_cells) {
            if (bc.gx == safe_st.gx && bc.gz == safe_st.gz) hit_build = true;
        }
        CHECK(!hit_build);
        CHECK(safe_st.gz <= 263 || safe_st.gx <= 429);

        // 回归：东北象限蓝图北侧即便存在大片沙滩 OpenArea（z=280..292），也必须优先向岛屿中心 (416,208)
        // 的内陆侧扩展，绝不越过 max_gz=279 飞入北侧黄虚线禁建沙滩！
        std::vector<bp::WorldCell> beach_edge_oa;
        for (int z = 254; z <= 292; ++z) {
            for (int x = 420; x <= 460; ++x) {
                beach_edge_oa.push_back(bp::WorldCell{x, z});
            }
        }
        std::vector<bp::WorldCell> nw_moat_cells;
        for (int z = 265; z <= 279; ++z) {
            for (int x = 430; x <= 444; ++x) {
                nw_moat_cells.push_back(bp::WorldCell{x, z});
            }
        }
        const auto inland_st = bp::choose_clean_staging_cell_from_open_area(
            bp::WorldCell{437, 272}, 430, 444, 265, 279, beach_edge_oa, {}, 0, nw_moat_cells);
        CHECK(inland_st.gz <= 279);
        CHECK(inland_st.gx <= 444);
        CHECK(inland_st.gx <= 427 || inland_st.gz <= 262);
    }

    // 回归：高置信唯一非周期短距移镜（MuMu 实测 r1=0.952, r2=0.625, margin=+0.327, cos=0.999, 0.41 vs 1.27 格）
    // 必须被采纳而绝不丢弃并叠加 +0.85 格开环漂移；同时低 margin 周期砖 -1 格混叠（r1=0.94, r2=0.86）继续被拦截！
    CHECK(bp::is_valid_ortho_pan_step_magnitude(0.408, 1.270, 0.862, 0.952, 0.625, 0.999, true));
    CHECK(!bp::is_valid_ortho_pan_step_magnitude(0.290, 1.330, 1.040, 0.940, 0.860, 0.999, true));
    CHECK(!bp::is_valid_ortho_pan_step_magnitude(0.408, 1.270, 0.862, 0.952, 0.625, 0.720, true));

    // 回归：并排双 3x3 抬升高台（6x3，共 18 顶点）在严格偏序 Painter's Order 下绝不互相死锁且零叠塔
    {
        std::vector<bp::TerrainCellPlanItem> side_by_side_elev;
        for (int vz = 250; vz <= 252; ++vz) {
            for (int vx = 458; vx <= 463; ++vx) {
                side_by_side_elev.push_back(bp::TerrainCellPlanItem{bp::WorldCell{vx, vz}, 3, 2, "plateau"});
            }
        }
        bp::BlueprintBuildResult b_sbs{};
        b_sbs.pack_id = "sbs_3x3_plateau";
        b_sbs.blueprint_id = "sbs_3x3_plateau";
        b_sbs.revision = 1;
        b_sbs.elevation_plan = bp::compile_elevation_build_plan(side_by_side_elev);
        CHECK(b_sbs.elevation_plan.passes.size() == 1u);
        CHECK(b_sbs.elevation_plan.passes[0].stamps.size() == 2u); // 2 个并排 3x3 印章

        FakeMobileRoadEnv env2;
        env2.in_road_mode = true;
        env2.single_tap_paves_immediately = true;
        env2.simulate_elevation_parallax = true;
        env2.simulate_3d_raycast_occlusion = true;
        env2.simulate_dual_vertex_cell_grid = true;
        env2.baseline_level = 2;
        env2.sim_clock = &clk;
        petit::TouchGuard guard2(env2, petit::capability_for_backend(petit::BackendMode::Root), &clk);
        petit::TaskContext ctx2{};
        ctx2.frames = &env2;
        ctx2.touch = &guard2;
        ctx2.ocr = &env2;
        ctx2.clock = &clk;
        ctx2.mapper = &mapper;

        bp::BlueprintBuildConfig cfg2{};
        cfg2.execution_mode = bp::BlueprintExecutionMode::VerifiedBatch;
        cfg2.batch_limit = 20;
        cfg2.max_cells_per_session = 100;
        cfg2.navigate_to_target = false;
        cfg2.overrides_dir = tmp.path / "sbs";
        const auto res2 = bp::run_blueprint_live_construction(ctx2, cfg2, b_sbs);
        CHECK(res2.ok);
        CHECK(res2.elevation_steps_applied == 18u);
        CHECK(res2.blocked_cells == 0u);
        for (int vz = 250; vz <= 252; ++vz) {
            for (int vx = 458; vx <= 463; ++vx) {
                const auto cr = std::make_pair(vx - 460, 251 - vz);
                CHECK(env2.cell_level_at(cr) == 3);
            }
        }
    }

    // 5. Shift-Left 回归：模拟保存退出星球建设后游戏清理 Fishing/SeaCatchingArea 仅保留 OpenArea + Navmesh 的实时目录，
    // 以及多账号并存场景：find_live_center_probe_cache_files 必须跳过 6 层强门禁并优先命中活跃 UID / 最新时间戳。
    {
        ScopedTempDir cache_tmp("bp_live_center_cache");
        const fs::path r_dir = cache_tmp.path / "game_files";
        const fs::path btid_old = r_dir / "BlockTerrainInfo" / "Uid_10001";
        const fs::path nav_old = r_dir / "Navmesh" / "Uid_10001";
        const fs::path btid_cur = r_dir / "BlockTerrainInfo" / "Uid_20002";
        const fs::path nav_cur = r_dir / "Navmesh" / "Uid_20002";
        fs::create_directories(btid_old);
        fs::create_directories(nav_old);
        fs::create_directories(btid_cur);
        fs::create_directories(nav_cur);
        // 旧账号放全套（含 Fishing/SeaCatchingArea），活跃账号模拟 Save+Exit 仅剩 4 层（无 Fishing/SeaCatchingArea）
        { std::ofstream(btid_old / "2_10000031_OpenArea.bin", std::ios::binary) << "old_oa"; }
        { std::ofstream(btid_old / "2_10000031_Fishing.bin", std::ios::binary) << "old_f"; }
        { std::ofstream(btid_old / "2_10000031_SeaCatchingArea.bin", std::ios::binary) << "old_s"; }
        { std::ofstream(nav_old / "navmesh_2_10000031_111.nav", std::ios::binary) << "old_nav"; }
        { std::ofstream(btid_cur / "2_10000040_OpenArea.bin", std::ios::binary) << "cur_oa"; }
        { std::ofstream(nav_cur / "navmesh_2_10000040_222.nav", std::ios::binary) << "cur_nav"; }

        const auto hit_uid = bp::find_live_center_probe_cache_files({r_dir}, 2, "20002", std::nullopt);
        CHECK(hit_uid.has_value());
        CHECK(hit_uid->uid == "20002");
        CHECK(hit_uid->map_id == 10000040);
        CHECK(hit_uid->open_area_path.filename() == "2_10000040_OpenArea.bin");
        CHECK(hit_uid->navmesh_path.filename() == "navmesh_2_10000040_222.nav");

        const auto hit_pinned = bp::find_live_center_probe_cache_files({r_dir}, 2, "", 10000040);
        CHECK(hit_pinned.has_value());
        CHECK(hit_pinned->map_id == 10000040);
        CHECK(hit_pinned->uid == "20002");
    }

    // 6. Shift-Left 回归：验证「推平场地」原语（flatten_lower 3->2、flatten_raise 1->2、clear_road 清旧路）直接从蓝图包编译执行！
    {
        ScopedTempDir flat_tmp("bp_site_flatten");
        const fs::path bp_dir = flat_tmp.path / "overrides" / "blueprints";
        fs::create_directories(bp_dir);
        {
            std::ofstream ofs(bp_dir / "site_flatten_test.json", std::ios::binary | std::ios::trunc);
            ofs << R"({
  "packId": "site_flatten_test",
  "blueprintId": "site_flatten_test",
  "revision": 1,
  "targets": [
    {"id": "h1", "kind": "terrain", "gx": 450, "gz": 249, "width": 1, "height": 1, "set": {"buildLevel": 2, "terrainTag": "flatten_lower"}},
    {"id": "p1", "kind": "terrain", "gx": 451, "gz": 249, "width": 1, "height": 1, "set": {"buildLevel": 2, "terrainTag": "flatten_raise"}},
    {"id": "c1", "kind": "terrain", "gx": 450, "gz": 251, "width": 3, "height": 3, "set": {"buildLevel": 2, "terrainTag": "clear_road"}}
  ]
})";
        }
        FakeMobileRoadEnv fenv;
        fenv.in_road_mode = true;
        fenv.single_tap_paves_immediately = true;
        fenv.simulate_elevation_parallax = true;
        fenv.simulate_dual_vertex_cell_grid = true;
        fenv.baseline_level = 2;
        fenv.elevation_cells[{-1, 2}] = 3; // h1=(450,249) starts at 3F (relative to bbox center (451,251))
        fenv.elevation_cells[{0, 2}] = 1;  // p1=(451,249) starts at 1F
        fenv.sim_clock = &clk;
        petit::TouchGuard fguard(fenv, petit::capability_for_backend(petit::BackendMode::Root), &clk);
        petit::TaskContext fctx{};
        fctx.frames = &fenv;
        fctx.touch = &fguard;
        fctx.ocr = &fenv;
        fctx.clock = &clk;
        fctx.mapper = &mapper;

        bp::BlueprintBuildResult b_flat{};
        b_flat.pack_id = "site_flatten_test";
        b_flat.blueprint_id = "site_flatten_test";
        b_flat.revision = 1;
        b_flat.snapshot_status = "MISSING_WORLD_SNAPSHOT";
        bp::BlueprintBuildConfig cfg_flat{};
        cfg_flat.execution_mode = bp::BlueprintExecutionMode::VerifiedBatch;
        cfg_flat.verify_island_match = false;
        cfg_flat.conflict_policy = bp::BlueprintConflictPolicy::SkipUnknownSafeOnly;
        cfg_flat.batch_limit = 20;
        cfg_flat.max_cells_per_session = 100;
        cfg_flat.navigate_to_target = false;
        cfg_flat.overrides_dir = flat_tmp.path / "overrides";
        const auto rf = bp::run_blueprint_live_construction(fctx, cfg_flat, b_flat);
        CHECK(rf.ok);
        CHECK(rf.elevation_steps_applied == 2u);
        CHECK(rf.verified_cells == 9u);
        CHECK(rf.missing_material_cells == 0u);
        CHECK(fenv.cell_level_at({-1, 2}) == 2);
        CHECK(fenv.cell_level_at({0, 2}) == 2);
    }

    std::cout << "[PASS] test_four_layer_mini_fishing_pond_elevation_water_road_stamps\n";
}

void test_bare_snow_multi_pan_never_false_zero_motion() {
    // Shift-Left 回归测试：无任何自然地形锚点的纯冷白雪空地上执行跨视口 6x4 铺路，
    // 验证移镜穿过纯白雪地时绝不再因裸 ground_mad < 2.8 / ortho_zmad < 3.2 误判 ZERO_MOTION 死循环！
    ScopedTempDir tmp("bare_snow_pan");
    const fs::path bp_dir = tmp.path / "overrides" / "blueprints";
    std::error_code ec;
    fs::create_directories(bp_dir, ec);
    {
        std::ofstream ofs(bp_dir / "pan_joystick_calib.json", std::ios::binary | std::ios::trunc);
        ofs << R"({"schemaVersion":2,"panPxPerSecX":210.0,"panPxPerSecY":175.0,"panBiasPxX":-12.6,"panBiasPxY":-10.5})";
    }

    FakeMobileRoadEnv env;
    env.bare_snow_ground = true;
    env.cam_shift_x = -240; // 初始镜头偏置 3+ 格，强迫在全白纯雪地上执行多步摇杆移镜
    DummyClock clock;
    env.sim_clock = &clock;
    petit::TouchGuard guard(env, petit::capability_for_backend(petit::BackendMode::Root), &clock);
    petit::CoordMapper mapper(1280, 720);

    petit::TaskContext ctx{};
    ctx.frames = &env;
    ctx.touch = &guard;
    ctx.ocr = &env;
    ctx.clock = &clock;
    ctx.mapper = &mapper;

    std::vector<bp::RoadCellPlanItem> items;
    for (int row = 0; row < 4; ++row) {
        for (int col = 0; col < 10; ++col) {
            const std::string mat = (((row + col) & 1) == 0) ? "tile-01-raw-sand" : "tile-21-retro-street";
            items.push_back({{410 + col, 269 - row}, 1, mat, "", "", "snow_pan"});
        }
    }
    bp::BlueprintBuildResult b0{};
    b0.pack_id = "bare_snow_pan";
    b0.blueprint_id = "bare_snow_pan";
    b0.revision = 1;
    b0.road_plan = bp::compile_road_build_plan(items);

    bp::BlueprintBuildConfig cfg{};
    cfg.execution_mode = bp::BlueprintExecutionMode::VerifiedBatch;
    cfg.batch_limit = 16;
    cfg.max_cells_per_session = 80;
    cfg.overrides_dir = tmp.path / "overrides";

    const auto r = bp::run_blueprint_live_construction(ctx, cfg, b0);
    CHECK(r.ok);
    CHECK(r.verified_cells == 40u);
    CHECK(r.blocked_cells == 0u);
    CHECK(r.camera_pans >= 4u);
    CHECK(r.saved_in_game);
}

} // namespace

int main() {
    test_catalog_and_vision_primitives();
    test_full_live_construction_and_idempotent_resume();
    test_unready_screen_blocks_zero_pave();
    test_delayed_world_entry_animation_and_pave();
    test_material_replace_keeps_identical_anchor_and_same_material_noop();
    test_world_tile_bijection_and_require_nav_fail_closed();
    test_calibrate_existing_green_cursor_zero_stray_pave();
    test_large_perler_bead_multi_pan_zero_drift_and_stamps();
    test_bare_snow_dropped_commit_never_false_verified();
    test_ortho_mosaic_slam_recovers_from_severe_pan_speed_error();
    test_dropped_pan_touch_zero_motion_never_hallucinates_drift();
    test_slam_large_jump_rejects_low_margin_bypass();
    test_probe_road_preview_box_ignores_nearby_green_foliage();
    test_left_joystick_exclusion_and_ortho_zero_motion_dominant();
    test_four_layer_mini_fishing_pond_elevation_water_road_stamps();
    test_bare_snow_multi_pan_never_false_zero_motion();
    if (g_failures > 0) {
        std::cerr << "Total failures: " << g_failures << "\n";
        return 1;
    }
    std::cout << "test_bp_live_runner: ALL PASS\n";
    return 0;
}
