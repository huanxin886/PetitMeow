#pragma once

#include <array>
#include <cstddef>
#include <cstdint>
#include <filesystem>
#include <map>
#include <optional>
#include <set>
#include <string>
#include <string_view>
#include <utility>
#include <vector>

#include "petit/blueprint/blueprint_plan_compiler.hpp"
#include "petit/blueprint/task_blueprint_build.hpp"
#include "petit/image.hpp"
#include "petit/tasks.hpp"
#include "petit/types.hpp"

namespace petit::blueprint {

// 移动端 1280x720「星球建设 -> 路面」实机标定 UI 常量（基于 MuMu 720p 实测校验）。
struct MobileRoadUiSpec {
    // 1. 主世界与星球建设顶栏入口（Tab #1 物品 / Tab #2 路面 / Tab #3 山体 / Tab #4 河流）
    Point world_planet_build_btn{1139, 46};
    Point top_road_tab_btn{202, 53};
    Point top_terrain_tab_btn{301, 50};
    Point top_water_tab_btn{401, 50};
    Point top_exit_btn{1212, 46};
    Rect top_build_items_label_roi{56, 84, 92, 34};
    Rect top_road_label_roi{165, 88, 72, 28};
    Rect top_terrain_label_roi{265, 88, 72, 28};
    Rect top_water_label_roi{365, 88, 72, 28};
    Rect bottom_build_subtab_roi{20, 434, 240, 42};

    // 2. 底部子页签与当前选中材质名 OCR 框
    Point subtab_road_btn{67, 454};
    Point subtab_stamp_btn{166, 452};
    Rect selected_material_name_roi{1020, 438, 250, 34};

    // 3. 底部材质槽位条（横向步进 101.5px，单页最多可见 11 槽，支持左右翻页）
    int slot_first_x = 85;
    double slot_step_x = 101.5;
    int slot_center_y = 548;
    int slot_box_w = 104;
    int slot_box_h = 108;
    int slots_per_page = 11;
    int max_material_pages = 4;
    Point slot_swipe_right{1080, 548};
    Point slot_swipe_left{260, 548};

    // 4. 底部深色工具栏（铺设 / 清除 / 修边 / 移动物品 + 三档笔刷滑块）
    Point tool_pave_btn{79, 659};
    Point tool_clear_btn{167, 659};
    Point tool_trim_btn{255, 659};
    Point tool_move_btn{343, 659};
    Rect tool_label_roi{405, 642, 120, 32};

    Rect brush_label_roi{932, 644, 68, 30};
    Point brush_1_pt{1027, 659};
    Point brush_2_pt{1121, 659};
    Point brush_3_pt{1215, 659};

    // 5. 右侧编辑操作圆钮（有未保存修改时点亮为高亮度低饱和米白实心圆钮）
    Point undo_btn{1212, 247};
    Point redo_btn{1212, 326};
    Point save_btn{1212, 402};
    int right_btn_radius = 26;

    // 6. 左侧镜头平移摇杆（MuMu 1280x720 最小二乘圆拟合实测圆心 (144, 372)，亮环半径 32px，满推恒速半径 54px）
    Point pan_joystick_center{144, 372};
    int pan_joystick_radius = 54;
    // 安全铺装视口（中心 x=620）：MuMu 1280x720 实机双实验标定：
    // - 左侧平移摇杆隐藏触控区覆盖 x<=295, y>=210（单击 (260,260)/(283,227) 会触发镜头强推 -35px X/+28px Y，x>=300 实测 0 位移）；
    // - 右侧裸雪地逐点实测 x<=860 100% 落砖，x>=905 游戏静默拒铺；
    // 故收紧至 x∈[305, 935]（1x1 落点 x∈[358, 882]，3x3 中心 x∈[420, 820]），彻底隔离左摇杆误触与右侧拒铺区。
    Rect safe_viewport{305, 125, 630, 290};
    Point neutral_park_pt{1060, 145};
    Point neutral_park_alt_pt{320, 145};

    // 7. 底部「印花 -> 绿茵场」白线印花实测 UI 坐标（5 种基础线型 + 右下角「旋转图案」按钮）
    Point stamp_greenfield_card_btn{597, 544};
    Point stamp_back_btn{62, 580};
    int stamp_slot_first_x = 153;
    double stamp_slot_step_x = 101.5;
    int stamp_slot_y = 549;
    Point stamp_rotate_btn{1132, 662};

    // 8. 3D 俯视高差视差补偿参数（MuMu 1280x720 实测：相对基准 2 层，每升 +1 层顶面上移 -40px 且横向透视放大 5.5%，降 -1 层下移 +40px）
    double elevation_parallax_y_px_per_level = -40.0;
    double elevation_parallax_x_scale_per_level = 0.055;
};

// 单种铺装路砖目录条目（与 resource/resource/data/blueprint/road_materials.json 保持一致）。
struct RoadMaterialEntry {
    std::string id;
    int index = 0;
    std::string csv_code;
    std::string name_zh;
    std::string name_en;
    std::vector<std::string> aliases;
    std::string color_group;
};

// 预览光标视觉探针结果（绿色可铺 / 红色障碍阻挡）。
struct PreviewProbeResult {
    bool found = false;
    bool blocked = false;
    Point center{};
    Rect bbox{};
    int green_pixels = 0;
    int red_pixels = 0;
    double red_overlap_ratio = 0.0;
};

// 视口网格几何标定结果（世界格 <-> 1280x720 屏幕像素，支持 3x3 3D 透视单应性矩阵 H）。
struct RoadViewportCalibration {
    bool calibrated = false;
    WorldCell anchor_cell{};
    double anchor_px_x = 560.0;
    double anchor_px_y = 260.0;
    double cell_w_px = 76.0;
    double cell_h_px = 67.0;
    // 3x3 透视单应性 H：将相对当前镜头世界中心 (gx - cam_anchor_gx, gz - cam_anchor_gz) 精确映射到 1280x720 像素，
    // 彻底消除 3D 俯视梯形透视缩放与 ~2.5° 偏航倾斜引起的画面四角错格误差。
    bool has_homography = false;
    std::array<double, 9> homography = {76.0, 0.0, 560.0, 0.0, -67.0, 260.0, 0.0, 0.0, 1.0};
    std::array<double, 9> inv_homography = {1.0 / 76.0, 0.0, -560.0 / 76.0, 0.0, -1.0 / 67.0, 260.0 / 67.0, 0.0, 0.0, 1.0};
    double cam_anchor_gx = 0.0;
    double cam_anchor_gz = 0.0;
    double homography_rms_px = 0.0;

    // 左摇杆两参数线性模型：shift_px = pan_px_per_sec * hold_s + pan_bias_px（含启动延迟或松手滑行惯性）
    double pan_px_per_sec_x = 278.0;
    double pan_px_per_sec_y = 248.0;
    double pan_bias_px_x = 0.0;
    double pan_bias_px_y = 0.0;
    double pan_deadtime_s = 0.06;
    bool pan_joystick_calibrated = false;

    // 标定所在平地基准层（默认 2 层）及 3D 高差视差系数（同层时 dl==0 退化为精确 world_to_screen）
    int reference_build_level = 2;
    double elevation_parallax_y_px_per_level = -40.0;
    double elevation_parallax_x_scale_per_level = 0.055;

    [[nodiscard]] double pan_cells_per_sec_x() const noexcept {
        return cell_w_px > 1.0 ? (pan_px_per_sec_x / cell_w_px) : 0.0;
    }
    [[nodiscard]] double pan_cells_per_sec_y() const noexcept {
        return cell_h_px > 1.0 ? (pan_px_per_sec_y / cell_h_px) : 0.0;
    }
    [[nodiscard]] Point world_to_screen(WorldCell cell) const noexcept;
    [[nodiscard]] Point world_to_screen_at_level(WorldCell cell, int build_level) const noexcept;
    // Tab #3「山体」与 Tab #4「河流」作用于 UBLK F6/F7 顶点栅格 (vx, vz)，相对 F8/F11 路面格中心 (gx+0.5, gz+0.5)
    // 严格偏移 (-0.5, -0.5) 格（西偏半格、南偏半格），再叠加 3D 高差视差。
    [[nodiscard]] Point world_vertex_to_screen_at_level(WorldCell vertex, int build_level) const noexcept;
    [[nodiscard]] std::optional<std::pair<double, double>> screen_to_world_rel(double sx, double sy) const noexcept;
    [[nodiscard]] std::optional<std::pair<double, double>> screen_to_world_rel_at_level(
        double sx, double sy, int build_level) const noexcept;
    [[nodiscard]] Rect safe_rect_for_brush(const Rect& viewport, int brush_size, int margin_px = 16) const noexcept;
};

// 从 >=4 组 (rel_gx, rel_gz) -> (screen_x, screen_y) 对应点通过归一化 DLT 拟合 3x3 透视单应性矩阵与逆矩阵。
bool fit_road_viewport_homography(
    const std::vector<std::pair<std::pair<double, double>, std::pair<double, double>>>& world_rel_to_px,
    std::array<double, 9>& out_h,
    std::array<double, 9>& out_inv_h,
    double& out_rms_px) noexcept;

// 动态发现的底部材质槽位记录（按页码与槽位索引定位，绝不写死固定序号）。
struct DiscoveredMaterialSlot {
    std::string material_id;
    std::string observed_name;
    int page_index = 0;
    int slot_index = 0;
    Point tap_point{};
    bool gold_frame_confirmed = false;
};

// 单格本机执行流水记录（与 Kotlin BlueprintExecutionJournal 5 元组幂等键对齐）。
struct LiveJournalEntry {
    std::string blueprint_id;
    int revision = 1;
    std::string target_id;
    int gx = 0;
    int gz = 0;
    std::string state; // "VERIFIED" | "BLOCKED" | "WAITING_SYNC"
    std::string material_id;
    std::int64_t updated_at_ms = 0;
};

// L3 实机自动建设执行结果。
struct BlueprintLiveRunResult {
    bool ok = false;
    bool calibration_passed = false;
    bool zero_touch_guaranteed = true;
    bool saved_in_game = false;
    bool navigated_to_target = false;
    std::string stop_code;
    std::string message;

    WorldCell target_anchor_cell{};
    WorldCell arrived_world_cell{};
    double arrival_error_tiles = 0.0;
    bool center_cache_calibrated = false;
    WorldCell center_probe_correction{0, 0};

    std::size_t planned_runs = 0;
    std::size_t planned_cells = 0;
    std::size_t elevation_steps_applied = 0;
    std::size_t water_cells_applied = 0;
    std::size_t verified_cells = 0;
    std::size_t skipped_journal_cells = 0;
    std::size_t blocked_cells = 0;
    std::size_t missing_material_cells = 0;
    std::size_t material_switches = 0;
    std::size_t brush_switches = 0;
    std::size_t camera_pans = 0;
    std::size_t grid_phase_resnaps = 0;
    std::size_t mosaic_loop_closures = 0;
    std::size_t stamped_cells = 0;
    std::size_t save_commits = 0;

    RoadViewportCalibration calibration{};
    std::vector<std::string> missing_materials;
    std::vector<std::string> warnings;
};

// --------------------------- 可独立单测的纯视觉与目录原语 ---------------------------

// world-cell-v1 (gx, gz) <-> 缓存岛屿栅格 TileCoord (col, row) 精确双向换算（与 WorldGrid::grid_position 严格同构）。
[[nodiscard]] Point world_cell_to_nav_grid_tile(WorldCell cell,
                                                int grid_gx_min,
                                                int grid_gz_min,
                                                int grid_height) noexcept;
[[nodiscard]] WorldCell nav_grid_pos_to_world_cell(double tile_x,
                                                   double tile_y,
                                                   int grid_gx_min,
                                                   int grid_gz_min,
                                                   int grid_height) noexcept;

// 从实时地图缓存 BlockTerrainInfo/*_OpenArea.bin 单顶点抬升前后的差集反推出精确世界顶点 (vx, vz)：
// 实机已验证在平地上单点抬升 1 个顶点 (vx, vz) 会在保存并退出星球建设后于 OpenArea.bin 立刻移除
// 严格对称的 4x4 区域 [vx-2..vx+1] x [vz-2..vz+1]，故 vx = min_gx + 2, vz = min_gz + 2（零误差锁定中心）。
// 采用 4-邻域连通域分解 + expected_near 过滤，彻底免疫岛上巡游 NPC 移动造成的 3x3 干扰孔洞。
[[nodiscard]] std::optional<WorldCell> resolve_single_vertex_probe_from_open_area_diff(
    const std::vector<WorldCell>& before_open,
    const std::vector<WorldCell>& after_open,
    std::optional<WorldCell> expected_near = std::nullopt) noexcept;

// 从实时地图缓存 Navmesh/*.nav (NVDB) 单顶点抬升前后的 3D 高度差/孔洞反推精确世界顶点 (vx, vz)：
// 当探针位于坑边/崖边等非 OpenArea 区域时兜底生效，完全免疫岛上巡游 NPC 干扰。
[[nodiscard]] std::optional<WorldCell> resolve_landmark_vertex_from_nvdb_diff(
    const std::vector<std::pair<WorldCell, float>>& before_heights,
    const std::vector<std::pair<WorldCell, float>>& after_heights,
    std::optional<WorldCell> expected_near = std::nullopt) noexcept;

// 蓝图中心标识物实时缓存发现结果：仅依赖 OpenArea.bin（及可选 Navmesh/*.nav），
// 免疫保存退出星球建设后游戏清理 Fishing/SeaCatchingArea 导致的 6 层强门禁拒收。
struct LiveCenterProbeCacheFiles {
    std::filesystem::path open_area_path;
    std::filesystem::path navmesh_path;
    std::string uid;
    int scene = 2;
    int map_id = 0;
    std::uint64_t mtime_ticks = 0;
};
[[nodiscard]] std::optional<LiveCenterProbeCacheFiles> find_live_center_probe_cache_files(
    const std::vector<std::filesystem::path>& roots,
    int scene,
    std::string_view preferred_uid = {},
    std::optional<int> preferred_map_id = std::nullopt);

// 基于实时 OpenArea.bin 与 NVDB 高程，在蓝图中心及周边自动挑选干净 5x5 基线层平地落脚标定点：
// 1) 若提供 nvdb_heights 与 required_build_level，严格过滤掉非基线层平地（如已下挖的 1 层池底），防止标定物压毁前序成品；
// 2) 若提供 avoid_cells（本轮待施工格），优先挑选距中心最近且与待施工格留出缓冲间距的干净 5x5 平地，
//    保证物理标定物在全部施工完成后再清除时，既不阻碍施工也不在成品上留洞。
[[nodiscard]] WorldCell choose_clean_staging_cell_from_open_area(
    WorldCell preferred_center,
    int min_gx,
    int max_gx,
    int min_gz,
    int max_gz,
    const std::vector<WorldCell>& open_area,
    const std::vector<std::pair<WorldCell, float>>& nvdb_heights = {},
    int required_build_level = 0,
    const std::vector<WorldCell>& avoid_cells = {}) noexcept;

// 将 15 种有向白线印花 ID 映射为「绿茵场」子槽位 (0..4) 与顺时针旋转次数 (0..3)。
struct WhiteLineStampSlotMapping {
    int slot_index = 0;  // 0: 直线, 1: T字, 2: 十字, 3: 直角弯角, 4: 弧形弯角
    int rotations = 0;   // 0..3 次点击「旋转图案」
};
[[nodiscard]] std::optional<WhiteLineStampSlotMapping> resolve_white_line_stamp_slot(
    std::string_view stamp_id) noexcept;

// 校验正射移镜步幅合理性：
// - 已标定摇杆且偏离预期 >0.65 格时，默认要求 ortho_mag >= 0.55 * exp 以拦截周期砖 -1 格混叠；
// - 若正射相关峰为极高置信唯一非周期峰（r1>=0.90 且 margin>=0.22 且与推杆方向共线 cos>=0.90），
//   说明是模拟器触控略短的真实短距移镜，放宽至 >=0.22 * exp，严防丢弃真实短移并凭空叠加开环漂移！
[[nodiscard]] bool is_valid_ortho_pan_step_magnitude(
    double ortho_mag,
    double exp_cells_mag,
    double step_exp_err,
    double r1,
    double r2,
    double cos_theta,
    bool joystick_calibrated) noexcept;

// 从 ResourceResolver（优先 overrides/resource 的 blueprint/road_materials.json）加载 29 材质表；
// 缺失或不可读时自动回退内置完整 29 材质表。
[[nodiscard]] std::vector<RoadMaterialEntry> load_road_material_catalog(const ResourceResolver* resolver);

// 按 ID、中文名、英文名、别名或 CSV 码解析材质（兼容 OCR 轻度空白/标点噪声）。
[[nodiscard]] std::optional<RoadMaterialEntry> resolve_road_material_text(
    std::string_view raw_text,
    const std::vector<RoadMaterialEntry>& catalog);

// 检测指定材质卡片外框是否呈现游戏选中态金色高亮边框（HSV 16..38, S>=95, V>=185）。
[[nodiscard]] bool has_gold_selection_frame(const ImageView& frame, Point slot_center, int box_w = 104, int box_h = 108);

// 检测右侧撤销/重做/保存圆形按钮是否已点亮为高亮度低饱和米白实心圆钮。
[[nodiscard]] bool is_right_action_button_lit(const ImageView& frame, Point center, int radius = 26);

// 在预期像素点附近探测绿色可铺预览框与红色阻挡重叠占比（overlap >= 0.08 强制判 blocked）。
[[nodiscard]] PreviewProbeResult probe_road_preview_box(const ImageView& frame,
                                                        Point expected_center,
                                                        int search_radius_x = 120,
                                                        int search_radius_y = 95);

// 对比落砖前后同一区域裸露足迹的平均绝对像素差（MAD），用于中性停泊回执。
[[nodiscard]] double compute_patch_mad(const ImageView& before, const ImageView& after, const Rect& roi);

// 校验正射世界拼接图 SLAM 闭环跳变置信度：
// 小残差（<=0.55 格）允许高相关区相对残差比判峰；大跳变（>0.55 格）禁用低 margin 旁路，
// 强制要求高绝对峰值间隔，防止空雪地或重复砖纹触发虚假大跨度拉偏。
[[nodiscard]] bool is_valid_mosaic_slam_match(double jump_cells,
                                              double r1,
                                              double r2,
                                              bool tight_window) noexcept;

// 判定全图去光标正射配准是否明确锁定在零位移主峰 (0,0)：
// 当摇杆漏触或保存后输入冻结导致镜头未动但残余提示条/光照把 ortho_zmad 抬高时，
// 优先采信全图正射 (0,0) 主峰（r1>=0.58 且领先次峰 >=0.08），阻断周期砖纹上模板回退误吸邻格并凭空叠加 1.3 格漂移。
[[nodiscard]] bool is_ortho_zero_motion_dominant(double d_cam_gx,
                                                 double d_cam_gz,
                                                 double r1,
                                                 double r2) noexcept;

// 抗云朵 3x3 高方差子块中位数互相关位移测量：返回景物相对位移 (dx, dy) 像素（镜头向右移则景物向左移 dx<0）。
[[nodiscard]] std::optional<std::pair<double, double>> measure_camera_shift_px(const ImageView& before,
                                                                               const ImageView& after);

// 读写 `<overrides>/blueprints/execution_journal.json`（5 元组幂等去重 + 原子替换）。
[[nodiscard]] std::vector<LiveJournalEntry> load_live_execution_journal(const std::filesystem::path& journal_path);
[[nodiscard]] bool save_live_execution_journal_atomic(const std::filesystem::path& journal_path,
                                                      const std::vector<LiveJournalEntry>& entries);

// --------------------------- L3 主入口 ---------------------------

// 在已通过 B0 契约校验的蓝图基础上，执行移动端 1280x720 实机视觉标定与分批核验自动建设：
// 1. 实机视觉门禁：确认已进入「星球建设 -> 路面」模式、校验工具栏与地面单格像素步距，未通过即零落砖拦截；
// 2. 动态材质发现：仅扫描当前蓝图所需的材质，零硬编码槽位顺序，未解锁材质诚实标 Blocked 并提示一键替换；
// 3. 按 RoadBuildPlan 执行：优先 3x3 共线连铺与 1x1 精准二次点落砖，每步均做红框防障碍与移开光标回执；
// 4. 批尾点击右侧软盘保存并原子写入 execution_journal.json，确保断点续铺幂等安全。
BlueprintLiveRunResult run_blueprint_live_construction(TaskContext& ctx,
                                                       const BlueprintBuildConfig& cfg,
                                                       const BlueprintBuildResult& b0_result,
                                                       const MobileRoadUiSpec& ui = {});

// 面向用户「进度」页签的简洁中文结果摘要。
[[nodiscard]] std::string format_blueprint_live_summary_cn(const BlueprintLiveRunResult& result);

} // namespace petit::blueprint
