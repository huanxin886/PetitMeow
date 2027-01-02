#pragma once

#include <cstdint>
#include <filesystem>
#include <functional>
#include <optional>
#include <string>
#include <string_view>
#include <vector>

#include "petit/image.hpp"
#include "petit/nav/flat_grid_stitch.hpp"
#include "petit/nav/homography_stitch.hpp"
#include "petit/nav/spherical_stitch.hpp"
#include "petit/tasks.hpp"
#include "petit/types.hpp"

namespace petit {

namespace nav {

// Open #1896 全岛高清「仅拼图」动作名与产物目录约定：
// 独立落盘至 <pi_root>/cache/islands/_stitches/<stitch_id>/{map.png, manifest.json}，
// 严禁读写或修改既有岛屿地形导航缓存（cache/islands/<island_id>/）。
inline constexpr std::string_view kHdStitchActionName = "PetitIslandHdStitch";
inline constexpr std::string_view kHdStitchesSubdirName = "_stitches";
inline constexpr std::string_view kHdStitchImageFileName = "map.png";
inline constexpr std::string_view kHdStitchManifestFileName = "manifest.json";

enum class HdStitchMode : std::uint8_t {
    HdDrag = 0,     // 仅拼图 · 高清拖扫（最大倍率 + 错列折返 + 南缘补采）
    PlanarGrid = 1, // 仅拼图 · 平面网格（区域负荷显示 + 最大倍率逐行平移）
};

[[nodiscard]] std::string_view hd_stitch_mode_wire_name(HdStitchMode mode) noexcept;
[[nodiscard]] HdStitchMode parse_hd_stitch_mode(std::string_view raw,
                                                HdStitchMode fallback = HdStitchMode::HdDrag) noexcept;

struct HdStitchConfig {
    std::filesystem::path pi_root;
    HdStitchMode mode = HdStitchMode::HdDrag;
    int max_cols = 14;
    int max_rows = 16;
    double overlap_ratio = 0.42;              // 高清拖扫期望重叠率 [0.35, 0.75]
    double min_pair_ncc = 0.30;               // 相邻瓦片最低配准 NCC [0.15, 0.90]
    double max_median_residual_px = 3.5;      // 配准残差中位数上限（超过拒绝发布半成品）
    double max_turn_dy_height_ratio = 0.57;   // 换行实测纵向位移上限比例（对齐 PR #1896）
    double tile_size_px = 32.0;
    bool enable_staggered_return = true;      // 错列折返：奇数行水平错半步增强弱纹理跨行支撑
    bool enable_south_edge_supplement = true; // 南缘补采：沿南物理边高重叠补扫防止栈桥截断
    bool require_16_by_9 = true;              // 严格 16:9 画幅检查（容差 ±0.03）
    bool apply_safe_crop = true;              // 使用 FlatGridCropSpec 裁除缩放条与底栏 UI
    bool repair_black_holes = true;
    bool share_quality_telemetry = false;     // 默认关闭；仅显式开启时发受限无 PII 摘要

    [[nodiscard]] static HdStitchConfig from_json(std::string_view json_text);
};

// 高清拖扫步距与错列折返几何参数。
struct HdSweepPlanParams {
    int crop_w = 0;
    int crop_h = 0;
    double overlap_ratio = 0.42;
    bool staggered_return = true;
    bool south_edge_supplement = true;
};

struct HdSweepStepGeometry {
    int step_x_px = 0;
    int step_y_px = 0;
    int stagger_offset_x_px = 0;
    int south_supplement_step_x_px = 0;
};

// 换行重叠实测校验结果。
struct HdTurnVerification {
    bool ok = false;
    bool exceeded_max_dy = false;
    double measured_dx_px = 0.0;
    double measured_dy_px = 0.0;
    double ncc = 0.0;
};

// 配准质量评估结果（质量不达标时拒绝发布成图）。
struct HdRegistrationQuality {
    bool passed = false;
    double min_pair_ncc = 0.0;
    double mean_pair_ncc = 0.0;
    double median_residual_px = 0.0;
    int stitched_count = 0;
    int input_count = 0;
    std::string failure_reason;
};

// 可选运行时地图交互钩子（nullptr 成员自动走生产 nav_session 实现；离线单测可注入无 UI Mock）。
struct HdStitchRuntimeHooks {
    std::function<bool(TaskContext&)> open_map;
    std::function<bool(TaskContext&)> close_map;
    std::function<bool(TaskContext&)> ensure_max_zoom;
    std::function<bool(TaskContext&, bool)> set_region_load_grid;
    std::function<void(TaskContext&, int, int, int, int, int)> swipe_no_inertia;
    std::function<void(TaskContext&, double)> sleep_s;
    std::function<std::filesystem::path(const TaskContext&, const std::filesystem::path&)> resolve_pi_root;
};

struct HdStitchResult {
    bool ok = false;
    std::string stitch_id;
    std::filesystem::path output_dir;
    std::filesystem::path image_path;
    std::filesystem::path manifest_path;
    std::string sha256;
    HdStitchMode mode = HdStitchMode::HdDrag;
    int width = 0;
    int height = 0;
    std::int64_t file_size_bytes = 0;
    int tile_count = 0;
    int stitched_count = 0;
    int rows = 0;
    int cols = 0;
    int south_supplement_tiles = 0;
    std::int64_t transparent_pixels = 0;
    double min_pair_ncc = 0.0;
    double mean_pair_ncc = 0.0;
    double median_residual_px = 0.0;
    OuterBorderLandRatios border{};
    OuterBorderLandRatios cropped_border{};
    std::string stage = "init";
    bool early_stop = false;
    std::string error;
};

// ---- 纯几何、安全校验与质量评估原语（供运行期与离线单测共享） ----

// 校验画幅是否严格满足 16:9（要求宽高 >= 320x180 且 |w/h - 16/9| <= 0.03）。
[[nodiscard]] bool is_valid_hd_stitch_aspect_16_9(int width, int height) noexcept;

// 严格 stitch_id 安全校验：仅允许 1..64 位 ASCII [A-Za-z0-9_-] 且首字符为字母/数字，杜绝路径穿越。
[[nodiscard]] bool is_safe_stitch_id(std::string_view id) noexcept;

// 生成时间戳 + 随机/确定性 8 位十六进制标识（格式 YYYYMMDD-HHMMSS-<8hex>）。
[[nodiscard]] std::string make_hd_stitch_id(std::int64_t epoch_ms, std::uint64_t entropy_seed = 0);

// 返回 <pi_root>/cache/islands/_stitches 及校验后的子目录路径。
[[nodiscard]] std::filesystem::path hd_stitches_root_dir(const std::filesystem::path& pi_root);
[[nodiscard]] Result<std::filesystem::path> hd_stitch_output_dir(const std::filesystem::path& pi_root,
                                                                 std::string_view stitch_id);

// 强制双区 UID 遮盖（fail-closed）：同时涂黑右下角常驻 UID 与手机标题栏 UID。
[[nodiscard]] bool apply_hd_stitch_dual_uid_mask(Image& img) noexcept;

// 计算错列折返与南缘补采的高清拖扫步距参数。
[[nodiscard]] HdSweepStepGeometry compute_hd_sweep_step_geometry(const HdSweepPlanParams& params) noexcept;

// 校验两行交界处的实测重叠位移，防止换行越界或弱纹理失配。
[[nodiscard]] HdTurnVerification verify_hd_row_turn(const ImageView& prev_frame,
                                                    const ImageView& next_frame,
                                                    const FlatGridCropSpec& crop_spec,
                                                    double expected_dy_px,
                                                    double max_turn_dy_height_ratio = 0.57);

// 结合跨列与南行重叠配准筛选南缘补采瓦片，剔除弱纹理漂移样本并写入对齐后参考坐标。
[[nodiscard]] std::vector<StitchTileInput> filter_south_edge_supplement_tiles(
    const std::vector<StitchTileInput>& main_tiles,
    const std::vector<StitchTileInput>& south_candidates,
    const FlatGridCropSpec& crop_spec,
    bool apply_safe_crop,
    double min_overlap_ncc);

// 评估拼接质量（防折叠、校验平均 NCC 与相邻对残差中位数上限）。
[[nodiscard]] HdRegistrationQuality evaluate_hd_stitch_quality(
    const std::vector<StitchTileInput>& tiles,
    const StitchResult& stitch,
    const HdStitchConfig& cfg);

// 将主扫图与可选南缘补采瓦片执行平面拼接、双 UID 强遮罩与原子落盘（绝不触碰岛屿导航缓存）。
[[nodiscard]] HdStitchResult stitch_and_save_hd_tiles(
    const std::vector<StitchTileInput>& main_tiles,
    const std::vector<StitchTileInput>& south_supplement_candidates,
    const std::filesystem::path& pi_root,
    const HdStitchConfig& cfg = {},
    std::string_view explicit_stitch_id = {},
    std::int64_t created_at_ms = 0);

// 全岛高清「仅拼图」详细入口（支持注入测试钩子，默认复用既有移动端开图与 flat_grid_stitch 拼接内核）。
[[nodiscard]] HdStitchResult run_hd_stitch_only_detailed(
    TaskContext& ctx,
    const HdStitchConfig& cfg = {},
    const HdStitchRuntimeHooks* hooks = nullptr);

} // namespace nav

// Action 标准入口（便于 MaaAgentServer 注册与离线测试直调）。
bool run_island_hd_stitch_only(TaskContext& ctx);
bool run_island_hd_stitch_only(TaskContext& ctx, const nav::HdStitchConfig& cfg);
bool run_island_hd_stitch_only(TaskContext& ctx, std::string_view params_json);

namespace nav {
using ::petit::run_island_hd_stitch_only;
} // namespace nav

} // namespace petit
