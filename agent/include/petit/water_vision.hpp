#pragma once

#include <array>
#include <memory>
#include <optional>
#include <string>
#include <string_view>
#include <vector>

#include "petit/coastal_ai.hpp"
#include "petit/coord_mapper.hpp"
#include "petit/image.hpp"
#include "petit/perception/onnx/fish_fusion.hpp"
#include "petit/resource_resolver.hpp"
#include "petit/types.hpp"

namespace petit {

enum class OceanLightingMode {
    None,
    DeepOcean,
    SunnyExt,
    DarkHaze,
    WarmCyanEmerald,
    DuskBlue,
    PlumTwilight,
    StrongSunsetGrayWorld,
    TropicalTeal,
    CoffeeMirror,
};

const char* ocean_lighting_mode_to_string(OceanLightingMode mode);

enum class RiverSeasonMode {
    None,
    CoolNight,
    WinterSnow,
    SpringSummerTeal,
    AutumnTeal,
    WhiteBalanced,
};

enum class OceanSide {
    None,
    Left,
    Right,
};

enum class FishQuality {
    Small,
    Medium,
    Large,
    Golden,
};

const char* fish_quality_to_string(FishQuality q);

struct OceanSegmentResult {
    // 320x180 工作分辨率二值掩膜（255=水域），兼顾移动端 30FPS 吞吐。
    Image mask_small;
    OceanLightingMode mode = OceanLightingMode::None;
    int strict_area_720 = 0;
    int ocean_area_720 = 0;
    double ocean_ratio = 0.0;
    double med_v = 0.0;
    double med_r_over_b = 0.0;
    double warm_ctx_ratio = 0.0;
    bool used_gray_world = false;
    bool from_onnx = false;
    bool used_tidal_branch = false;
    Image pre_tidal_mask_small;
    double pre_tidal_ocean_ratio = 0.0;
};

enum class CoastalSegFallbackReason {
    None,
    OnnxDisabled,
    ModelNotReady,
    InferenceFailed,
};

const char* coastal_seg_fallback_reason_to_string(CoastalSegFallbackReason reason) noexcept;

struct CoastalSceneSegment {
    OceanSegmentResult ocean;
    Image pier_mask_small;
    double pier_ratio = 0.0;
    bool from_onnx = false;
    // 语义分割来源显式标记与回退原因（供巡逻主链路日志/配置回执/离线回归断言使用）。
    bool used_coastal_seg_onnx = false;
    CoastalSegFallbackReason fallback_reason = CoastalSegFallbackReason::ModelNotReady;
    // 纯深海可钓掩膜与占比（ONNX 原始输出，不含 Branch 7b 赶海浅滩并入与白浪扩展），
    // 供浅滩滞留判定、地图返海到位校验与鱼影水域门控使用，杜绝浅滩假锁死循环。
    Image raw_deep_mask_small;
    double raw_deep_ocean_ratio = 0.0;
    bool used_tidal_fallback = false;
    // 与深海连通的翠绿/暗斑赶海浅滩掩膜与脚下浅滩涉水判定（独立于深海占比门限，防宽浅滩误判内陆）。
    Image tidal_mask_small;
    double tidal_ratio = 0.0;
    bool on_tidal_flat = false;
    // 内陆防越界与宽沙滩辅助观测（仅在 HUD 有效陆地区统计，绝不反向修改 ONNX 海面或栈桥掩膜）。
    double inland_grass_ratio = 0.0;
    double inland_snow_ratio = 0.0;
    double beach_sand_ratio = 0.0;
    // beach_seg.onnx 双模协同安全净化产物（仅在本帧触发 beach_seg 时填充，未触发保持 false / 空）。
    bool used_beach_seg_onnx = false;
    Image beach_sand_mask_small;  // 320x180 经 4 步过滤与 heal_beach_seg_mask 修复后的沙滩掩膜
    Image beach_shoal_mask_small; // 320x180 经 4 步过滤净化后的浅滩掩膜
};

struct RiverSegmentResult {
    Image mask_small;
    RiverSeasonMode mode = RiverSeasonMode::None;
    int river_area_720 = 0;
    double river_ratio = 0.0;
    double med_h = 0.0;
    double med_v = 0.0;
    bool rejected_map_overlay = false;
    bool rejected_coastal_beach = false;
};

struct CoastlineAnalysis {
    OceanSide side = OceanSide::None;
    double ocean_ratio = 0.0;
    double ahead_water_ratio = 0.0;
    double feet_water_ratio = 0.0;
    bool has_ahead_coast = false;
    std::optional<double> ahead_edge_x_720;
    std::optional<double> side_edge_x_720;
    std::optional<double> steer_err_x_720;
    // v0.2.0 凹湾门控与远海地平线回岸指标（均带安全 0.0 默认值）。
    double ahead_corridor_water_ratio = 0.0; // 720p x=540..740, y=230..410
    double front_ocean_ratio = 0.0;          // 720p x=480..800, y=110..260
    double horizon_ocean_ratio = 0.0;        // 720p x=12%..88%, y=0..30%
    double inward_bend_px = 0.0;             // (ahead_edge_x - side_edge_x) * inland_sign
};

struct BridgeGlideDecision {
    bool should_glide = false;
    bool abort_water_ahead = false;
    bool coast_lost = false;
    bool inland_jump = false;
};

struct FishShadow {
    int cx = 0;            // 原始帧坐标
    int cy = 0;
    Rect box{};            // 原始帧外接框
    int area_px_720 = 0;   // 归一化到 1280x720 的面积
    double peak_contrast = 0.0;
    double score = 0.0;
    bool is_gold = false;
    bool from_onnx = false;
    std::string branch;
    FishQuality quality = FishQuality::Medium;
};

enum class BobberState {
    None,
    Hit,   // 亮白实心/连续环：命中鱼影可松手抛竿
    Miss,  // 虚线/断环：在水面但未锁中鱼影
    Red,   // 陆地空心红圈：不可抛竿区（亦用于取消抛竿）
};

struct BobberHit {
    BobberState state = BobberState::None;
    Point center{};
    double score = 0.0;
    double scale = 1.0;
    double ring_cov = 0.0;
    int ring_transitions = 0;
    bool ai_used = false;
    ReticleClass ai_label = ReticleClass::None;
    double ai_confidence = 0.0;
    std::array<double, 4> ai_probs{};
};

struct CompetitorHit {
    bool detected = false;
    bool is_bobber = false; // true=珊瑚红浮漂, false=纯白细鱼线
    Point center{};
    int area_px_720 = 0;
};

struct BeachCollectible {
    Point center{};
    Rect box{};
    double saliency = 0.0;
    int area_px_720 = 0;
};

// 构建通用 HUD 遮蔽掩膜（255=可分析区域, 0=HUD 屏蔽区）。
// 传入 mapper 时按 safe_rect 真实边角坐标映射左下摇杆/右下按钮与顶栏，兼容 20:9 及挖孔屏；为 nullptr 时回退 16:9 比例。
Image build_hud_valid_mask_small(int w = 320,
                                 int h = 180,
                                 bool bazaar_layout = false,
                                 const CoordMapper* mapper = nullptr);

// 构建内陆鱼塘专用 HUD 遮蔽掩膜（255=可分析区域, 0=HUD 屏蔽区）。
// 保留顶栏、左上小地图与右侧动作/抛竿键遮罩不变，将左下角由整块 390×315 矩形收紧为精准圆形摇杆遮罩，
// 释放摇杆圆外左下近岸水面，消除贴脚好鱼被矩形盲区静默吞噬。
Image build_pond_hud_valid_mask_small(int w = 320,
                                      int h = 180,
                                      const CoordMapper* mapper = nullptr);

// 将 320x180 水域掩膜放大到原始帧尺寸。
Image upscale_water_mask(const ImageView& mask_small, int dst_w, int dst_h);

// ---- 海岸多光照水域分割（完整覆盖 #18 晴天/暗夜/清晨翡翠/黄昏晚霞/强日落/热带浅海/咖啡镜面） ----
OceanSegmentResult segment_open_ocean(const ImageView& frame_bgr,
                                      const CoordMapper* mapper = nullptr);

// 暮色/阴影沙滩空洞 Lab 自适应修复（320x192 尺度，seed >= 600 px 时生效；
// 严格按 |ΔL|<=52, |Δa|<=18, |Δb|<=32 并排斥真绿草/夜星草/深蓝海/暗影/白浪/木码头/人物剪影填充空洞）。
Image heal_beach_seg_mask(const ImageView& bgr_320x192,
                          const ImageView& sand_seed_320x192,
                          const ImageView& valid_mask_320x192,
                          const ImageView& exclude_mask_320x192 = {},
                          bool night_star_grass = false);

// 统一海岸场景分割：allow_onnx=true 且 CoastalSegmenterAI 就绪时始终先由 coastal_seg.onnx 出图；
// 若 beach_seg 就绪，则按帧率保护快路规则（!force_beach_seg 且已有明确深海 raw_deep>=0.14 && ocean>=0.22 时零开销跳过；
// 仅在疑难低海面帧或 force_beach_seg=true 时串行触发）执行 4 步双模安全融合；禁用/未加载/推理失败时回退纯 C++。
CoastalSceneSegment segment_coastal_scene(const ImageView& frame_bgr,
                                          const CoastalSegmenterAI* seg_ai = nullptr,
                                          const CoordMapper* mapper = nullptr,
                                          bool allow_onnx = true,
                                          const BeachSegmenterAI* beach_seg = nullptr,
                                          bool force_beach_seg = false);

// 将已推理完成的 coastal_seg.onnx 结果（及可选 beach_seg.onnx 结果）零重复推理组装为完整 CoastalSceneSegment。
CoastalSceneSegment build_coastal_scene_from_onnx_seg(const ImageView& frame_bgr,
                                                      const CoastalSegResult& seg,
                                                      const CoordMapper* mapper = nullptr,
                                                      const BeachSegResult* beach_seg_res = nullptr);

// 将 5 类合并轻分割（coastal_unified_seg）结果直接构造为完整 CoastalSceneSegment：
// 同步施加 HUD 遮罩与 4 前景掩膜强互斥，深海严格不混浅滩，直接置 used_beach_seg_onnx=true 跳过 beach_seg 二次推理与双网融合。
CoastalSceneSegment build_coastal_scene_from_unified_seg(const ImageView& frame_bgr,
                                                         const CoastalUnifiedSegResult& seg,
                                                         const CoordMapper* mapper = nullptr);

// 仅按场景几何与帧率保护快路判断是否需要触发 beach_seg 协同（不要求 beach_seg 已加载，便于真按需懒加载）。
bool needs_beach_seg_synergy(const ImageView& frame_bgr,
                             const CoastalSceneSegment& base_scene,
                             bool force_beach_seg = false);

// 在已有 coastal_seg 场景上按帧率保护快路门控串行补跑 beach_seg（供双模型并行汇合后复用，严禁并发超核）。
void apply_beach_seg_synergy_if_needed(const ImageView& frame_bgr,
                                       CoastalSceneSegment& scene,
                                       const BeachSegmenterAI* beach_seg,
                                       const CoordMapper* mapper = nullptr,
                                       bool force_beach_seg = false);

// 鱼影专用水域掩膜：仅保留真正的纯海面（优先 raw_deep_mask_small，再回退 pre_tidal/ocean），
// 并严格扣除一切浅滩与沙滩掩膜（tidal_mask_small / beach_shoal_mask_small / beach_sand_mask_small），
// 浅滩和沙滩不会生成鱼影，避免将浅滩浪花/海草/湿沙暗斑误判为鱼影。
OceanSegmentResult build_fish_shadow_ocean_mask(const CoastalSceneSegment& scene);

// 构建海钓非鱼硬排斥掩膜（320x180 单通道）：合并木码头 + 赶海浅滩 + beach_seg 浅滩 + 沙滩；
// 在未触发 beach_seg 时若提供 frame_bgr，还会将非深海区的大块暖色沙滩像素并入排斥区（避开深海内部孤立小洞），
// 供鱼影门禁一票否决，杜绝 6px 容差或 hollow 救活把浅滩/沙滩误报放行。
Image build_coastal_non_fish_exclusion_mask(const CoastalSceneSegment& scene,
                                            const ImageView& frame_bgr = {},
                                            const CoordMapper* mapper = nullptr);

// 鱼影专用双掩膜：合并 open_ocean 与平滑青绿/翡翠浅水（不污染巡逻导航掩膜）；
// 若提供 exclusion_mask_small，严禁将浅滩/沙滩/码头排斥像素补回鱼影水域。
Image segment_fish_water_candidates(const ImageView& frame_bgr,
                                    const OceanSegmentResult* cached_ocean = nullptr,
                                    const CoordMapper* mapper = nullptr,
                                    const ImageView& exclusion_mask_small = {});

// 将与已确认海面连通的冷色/中性高亮近海白浪并入海面掩膜（供岸线转向与扫海使用，排除木码头与角色剪影）。
Image extend_ocean_with_surf(const ImageView& bgr_frame,
                             const ImageView& ocean_mask,
                             const ImageView& pier_mask = {});

// ---- 河道、内陆鱼塘与星空街市运河分割 ----
bool is_map_overlay_frame(const ImageView& frame_bgr);
bool is_coastal_beach_scene(const ImageView& frame_bgr);
RiverSegmentResult segment_river_water(const ImageView& frame_bgr,
                                       const Vec3f* temporal_ref_bgr = nullptr);

// 内陆河流/鱼塘统一场景分割结果：优先消费 4 类 inland_seg.onnx，不足或未加载时回退 segment_river_water。
struct InlandWaterSceneSegment {
    Image white_line_mask;      // 原图尺寸白线掩膜（模型未就绪时为空）
    Image soil_mask;            // 原图尺寸耕种土路掩膜（4 类模型产出，3 类/纯 CV 时为空）
    RiverSegmentResult water;   // 统一水域结果（mask_small 为 320x180）
    Image hud_valid;            // 320x180 HUD 有效区掩膜
    Size size{};                // 原始帧尺寸
    bool from_onnx = false;
    int water_px = 0;           // 原图尺度有效水域像素数
    int soil_px = 0;            // 原图尺度耕种土路非零像素数
    bool valid = false;         // 是否满足最小可用水域门限
};

InlandWaterSceneSegment segment_inland_water_scene(const ImageView& frame_bgr,
                                                   const CoordMapper* mapper = nullptr,
                                                   const InlandSegmenterAI* inland_seg = nullptr,
                                                   bool allow_onnx = true);

// 320x180 水域掩膜有效占比与前向加权质心（供定点钓鱼场景判别与钓后视角回正共享）。
struct WaterMaskMetrics {
    double water_ratio = 0.0;      // 排除 HUD 与遮挡后水面占比 [0, 1]
    double centroid_x_norm = 0.5;  // 前向加权质心 X [0, 1]
    double centroid_y_norm = 0.35; // 前向加权质心 Y [0, 1]
    int valid_water_px = 0;        // 320x180 有效水面像素数
    int hud_valid_px = 0;          // 320x180 有效 HUD 像素数
};

WaterMaskMetrics compute_water_mask_metrics(const ImageView& water_mask_small,
                                            const CoordMapper* mapper = nullptr,
                                            bool bazaar_layout = false,
                                            const ImageView& exclude_mask_a = {},
                                            const ImageView& exclude_mask_b = {});

Image segment_bazaar_canal(const ImageView& frame_bgr, double* out_ratio = nullptr,
                           double* out_med_h = nullptr, double* out_med_s = nullptr,
                           double* out_med_r = nullptr);
bool is_bazaar_canal_water(const ImageView& frame_bgr);
Image segment_bazaar_bridge(const ImageView& frame_bgr);
double bazaar_cast_ellipse_ratio(double x_720, double y_720);

// ---- 水岸线估计、过桥盲走、障碍检测与陆地帧差 ----
OceanSide detect_ocean_side(const ImageView& mask_small);
double ahead_horizon_ocean_ratio(const ImageView& mask_small);
CoastlineAnalysis analyze_coastline(const ImageView& mask_small,
                                    OceanSide active_side,
                                    double desired_offset_px_720 = 165.0);
BridgeGlideDecision evaluate_bridge_glide(const CoastlineAnalysis& cur,
                                          std::optional<double> prev_ahead_edge_x_720,
                                          double ahead_water_abort = 0.35,
                                          double jump_threshold_px = 165.0);

// 仅在背海陆地低饱和固体/绿草上计算帧差，抑制海浪与角色自身晃动。
double coastal_scene_motion(const ImageView& prev_bgr,
                            const ImageView& cur_bgr,
                            OceanSide ocean_side);

// 信标寻路陆地帧差（屏蔽高饱和海面）。
double beacon_scene_motion(const ImageView& prev_bgr, const ImageView& cur_bgr);

// 前方走廊阻挡（巨型礁石墙 / 崖壁）检测。
bool has_ahead_boulder_wall(const ImageView& frame_bgr, const ImageView& mask_small);

// 近距离大面积立体巨石/岩崖阻挡检测（严格排除暖色沙滩、亮白雪地、矮小礁石、海面与木码头，供全模式巡海持续计时掉头）。
struct Close3DBoulderHit {
    bool detected = false;
    int area_px_720 = 0;
    int bbox_w_720 = 0;
    int bbox_h_720 = 0;
    double fwd_coverage = 0.0;
    double center_rock = 0.0;
    double left_walkable = 0.0;
    double right_walkable = 0.0;
    double v_span = 0.0;
    double dark_share = 0.0;
};
Close3DBoulderHit detect_close_3d_boulder_block(const ImageView& frame_bgr,
                                                const ImageView& ocean_mask_small = {},
                                                const ImageView& pier_mask_small = {});

// 沙滩 LAB 局部显著度可拾取物候选。
std::vector<BeachCollectible> detect_beach_collectibles(const ImageView& frame_bgr,
                                                        const ImageView& ocean_mask_small);

// ---- 品质分级与鱼影检测（纯视觉多分支 + ONNX 融合） ----
struct FishWaterGateDetail {
    bool passed = false;
    bool center_in_water = false;
    bool rescued_hollow_in_water = false;
    int interior_hits = 0;      // 鱼框 3x3 网格落入水域点数 [0..9]
    int ring_hits = 0;          // 鱼框外环 8 点落入水域点数 [0..8]
    int cardinal_ring_hits = 0; // 上下左右 4 正交外环落入水域点数 [0..4]
    int pier_hits = 0;          // 鱼框 3x3 网格落入木码头点数 [0..9]
    int exclusion_hits = 0;     // 鱼框 3x3 网格落入浅滩/沙滩等海钓非鱼排斥区点数 [0..9]
    bool rejected_by_exclusion = false; // 中心或 >=3/9 落入浅滩/沙滩排斥区直接判定无鱼
    double center_dist_px_720 = 0.0;
};

// 纯几何水域/木码头/浅滩沙滩排斥硬门禁评估（供 ONNX 主路径过滤与离线单测共享同一套判据）。
FishWaterGateDetail evaluate_fish_water_gate(const FishDetBox& box,
                                             int frame_w,
                                             int frame_h,
                                             double frame_s,
                                             const ImageView& water_mask_small,
                                             const ImageView& pier_mask_small = {},
                                             const std::vector<float>* dist_to_water_small = nullptr,
                                             double water_tol_px_720 = 6.0,
                                             bool strict_water_inside = false,
                                             bool bazaar_layout = false,
                                             const ImageView& exclusion_mask_small = {});

// 将已有 FishDetBox 列表严格套用当前帧 t 的 HUD / 木码头 / 浅滩沙滩排斥 / 6px 水域硬门禁 / 角色区 / exclude_xy 精滤为 FishShadow。
// 既被 detect_fish_shadows 主路径复用，也供双模型并行推理汇合后按本帧最新掩膜精滤使用。
std::vector<FishShadow> filter_onnx_fish_boxes(const ImageView& frame_bgr,
                                               const CoordMapper& mapper,
                                               const std::vector<FishDetBox>& boxes,
                                               const ImageView& water_mask_small,
                                               const ImageView& pier_mask_small = {},
                                               std::optional<Point> exclude_xy = std::nullopt,
                                               std::string_view target_quality = "all",
                                               double min_y_720 = 55.0,
                                               double max_y_720 = 585.0,
                                               double water_tol_px_720 = 6.0,
                                               bool strict_water_inside = false,
                                               bool bazaar_layout = false,
                                               double player_y_720 = 410.0,
                                               const ImageView& exclusion_mask_small = {},
                                               bool pond_circular_joystick = false);

// 瞄准期局部裁窗几何辅助：围绕目标上一帧锚点构造 720p 基准约 300x300 对齐缩放窗口，并判定是否触及窗口内缘。
Rect compute_aim_local_crop_rect(Point anchor_xy,
                                 int frame_w,
                                 int frame_h,
                                 double frame_s = 1.0,
                                 double window_px_720 = 300.0);
bool is_point_near_local_crop_edge(Point pt,
                                   const Rect& crop_roi,
                                   int frame_w,
                                   int frame_h,
                                   double frame_s = 1.0,
                                   double margin_px_720 = 32.0);

// 瞄准期局部裁窗过滤参数：允许内陆/街市保留完整场景过滤语义，避免被包装成海面兜底触发青色补水。
struct LocalFishCropFilterOptions {
    bool bypass_ocean_cyan_fallback = false;
    double conf_fish = 0.18;
    double conf_gold = 0.24;
    double min_y_720 = 55.0;
    double max_y_720 = 585.0;
    bool strict_water_inside = false;
    bool bazaar_layout = false;
    double player_y_720 = 410.0;
    ImageView route_exclusion_mask{};
    ImageView non_fish_exclusion_mask{}; // 海钓浅滩/沙滩/码头硬排斥掩膜（320x180 单通道，命中即判无鱼）
    bool pond_circular_joystick = false; // 内陆鱼塘启用精准圆形摇杆 HUD 有效区，不屏蔽摇杆外左下水域
};

// 瞄准期局部裁窗鱼影检测：在 crop_roi 内执行 ROI 推理并严格套用水域硬门禁映射回原图坐标。
std::vector<FishShadow> detect_fish_shadows_in_local_crop(
    const ImageView& frame_bgr,
    const CoordMapper& mapper,
    const Rect& crop_roi,
    const OceanSegmentResult& ocean,
    const FishDetectorOnnx& fish_onnx,
    const ImageView& pier_mask_small = {},
    std::optional<Point> exclude_xy = std::nullopt,
    std::string_view target_quality = "all",
    double water_tol_px_720 = 6.0,
    const LocalFishCropFilterOptions* filter_opts = nullptr);

FishQuality classify_fish_quality(const FishShadow& fish);
bool matches_target_quality(const FishShadow& fish, std::string_view target_quality);
void sort_fish_shadows(std::vector<FishShadow>& list,
                       const Point& player_pt,
                       std::string_view target_quality = "all");
std::vector<FishShadow> merge_fish_shadows(std::vector<FishShadow> primary,
                                           const std::vector<FishDetection>& onnx_dets,
                                           double dist_px = 42.0,
                                           double scale = 1.0);

std::vector<FishShadow> detect_fish_shadows(const ImageView& frame_bgr,
                                            const CoordMapper& mapper,
                                            const OceanSegmentResult* cached_ocean = nullptr,
                                            const FishDetector* fallback_detector = nullptr,
                                            bool use_onnx = true,
                                            std::optional<Point> exclude_xy = std::nullopt,
                                            std::string_view target_quality = "all",
                                            const FishDetectorOnnx* fish_onnx = nullptr,
                                            const ImageView& pier_mask_small = {},
                                            const ImageView& exclusion_mask_small = {});

// 内陆鱼塘水面光照分类与双色归一化（覆盖夕阳暖色与暗夜低照二次鱼影检测）。
enum class InlandWaterLighting {
    Normal = 0,
    WarmSunset = 1,
    DimNight = 2,
};

struct InlandWaterLightingInfo {
    InlandWaterLighting lighting = InlandWaterLighting::Normal;
    double mean_b = 0.0;
    double mean_g = 0.0;
    double mean_r = 0.0;
    int sampled_pixels = 0;
};

// 采样 water_mask 内部 1/4 像素判定夕阳暖色 (B < G*0.78 && B < 72 && G >= 30) 与暗夜 (max(B,G,R) < 88)。
InlandWaterLightingInfo classify_inland_water_lighting(const ImageView& frame_bgr,
                                                       const ImageView& water_mask);

// 按夕阳/暗夜通道系数变换 BGR 帧供二次鱼影检测（Normal 返回原图拷贝）。
Image normalize_inland_water_for_fish_det(const ImageView& frame_bgr,
                                          InlandWaterLighting lighting);

struct InlandPondFishDetectOptions {
    bool use_onnx = true;
    std::string_view target_quality = "all";
    double conf_fish = 0.35; // 对齐上游 #747 fish_det v8 多光照风格迁移增强阈值校准
    double conf_gold = 0.35;
    double min_y_720 = 55.0;
    double max_y_720 = 720.0;        // 放开内陆下俯鱼塘下底视野（解除 575.0 硬裁切）
    double water_tol_px_720 = 28.0;  // 内陆塘岸容差
    double dedup_dist_px_720 = 38.0; // 夕阳/暗夜二次检测合并去重半径
    bool budget_is_single_core = false;
    bool confirming = false;         // budget==1 时仅首检 0 鱼或 confirming 才补跑二次检测
    bool fast_water_only = false;    // 仅运行轻量级水体掩膜背景差分算法（~5-15ms/帧），用于巡航期间高频持续监测
    std::optional<Point> exclude_xy;
    ImageView route_exclusion_mask;  // 白线/路基排斥掩膜（自动绕开 water_mask，绝不误遮水中鱼影）
};

// 内陆鱼塘自下而上选鱼权重（对齐上游 #578 INLAND_BOTTOM_FIRST_Y_WEIGHT = 1.5）：
// 巡逻始终向上（-y）推进，屏幕底部（cy 更大）的邻近鱼影会率先移出视野，同品质内优先清理底部鱼影。
inline constexpr double kInlandBottomFirstYWeight = 1.5;

void sort_inland_fish_shadows(std::vector<FishShadow>& list,
                              const Point& player_pt,
                              std::string_view target_quality = "all",
                              double scale = 1.0);

std::vector<FishShadow> detect_inland_pond_fish_shadows(
    const ImageView& frame_bgr,
    const CoordMapper& mapper,
    const RiverSegmentResult& water,
    const FishDetectorOnnx* fish_onnx,
    const FishDetector* fallback_detector = nullptr,
    const InlandPondFishDetectOptions& opts = {});

std::vector<FishShadow> detect_river_fish_shadows(const ImageView& frame_bgr,
                                                  const CoordMapper& mapper,
                                                  const RiverSegmentResult* cached_river = nullptr,
                                                  const FishDetector* fallback_detector = nullptr,
                                                  bool use_onnx = true,
                                                  std::string_view target_quality = "all",
                                                  const FishDetectorOnnx* fish_onnx = nullptr,
                                                  bool inland_pond_mode = false);

std::vector<FishShadow> detect_bazaar_canal_fish(const ImageView& frame_bgr,
                                                 const CoordMapper& mapper,
                                                 const FishDetector* fallback_detector = nullptr,
                                                 bool use_onnx = true,
                                                 const FishDetectorOnnx* fish_onnx = nullptr);

// 星空街市避让竞争玩家：检测他人珊瑚红浮漂或纯白细鱼线。
CompetitorHit detect_bazaar_competitor(const ImageView& frame_bgr,
                                       const ImageView& canal_mask_small,
                                       std::optional<Point> self_bobber = std::nullopt);

// ---- 瞄准浮标检测（cast_bobber_hit.png / cast_bobber_miss.png + 环连续性 + ReticleClassifierAI + 陆地红圈） ----
class BobberDetector {
public:
    static constexpr double kMatchThreshold = 0.56;

    Result<bool> load_from_resolver(const ResourceResolver& resolver);
    void set_templates(const Image& hit_tpl, const Image& miss_tpl);
    bool has_templates() const { return !hit_hp_.empty() || !miss_hp_.empty(); }

    void set_reticle_classifier(const ReticleClassifierAI* reticle_ai) noexcept {
        reticle_ai_ = reticle_ai;
    }
    const ReticleClassifierAI* reticle_classifier() const noexcept { return reticle_ai_; }

    // 20:9 / safe_insets 友好全画面搜索区（保留顶 92*s、底 96*s、左右 24*s 边距）。
    static Rect full_search_rect(const ImageView& frame_bgr, const CoordMapper& mapper);

    BobberHit detect(const ImageView& frame_bgr,
                     const CoordMapper& mapper,
                     std::optional<Point> predicted_xy = std::nullopt,
                     const ReticleClassifierAI* reticle_ai = nullptr,
                     bool use_onnx = true) const;

    static std::optional<BobberHit> detect_red_land_ring(
        const ImageView& frame_bgr,
        const CoordMapper& mapper,
        const ReticleClassifierAI* reticle_ai = nullptr);
    // 纯 C++20 可分离 13x13 灰度顶帽滤波：从日落暖红沙滩中分离细红色瞄准环。
    static Image red_prominence_tophat_13x13(const ImageView& bgr);

    // #712 t=0.30s 右下抛竿摇杆红球极速无效早停检测：
    // 检测右下抛竿盘区域内鲜红小球像素 >= 400 * s²，比地面红叉淡入快 200-300ms 提前中止无效背海/朝陆起手。
    struct CastKnobRedCheck {
        bool is_red_invalid = false;
        int red_pixels = 0;
        double red_pixels_720 = 0.0;
        double threshold_pixels = 0.0;
        Point roi_center{};
    };
    static CastKnobRedCheck detect_cast_knob_red_invalid(
        const ImageView& frame_bgr,
        const CoordMapper& mapper,
        std::optional<Point> knob_center_hint = std::nullopt);

private:
    static Image make_whiteness_highpass(const ImageView& bgr);
    static BobberState classify_ring(const ImageView& bgr,
                                     const Point& center,
                                     double scale,
                                     double vertical_scale,
                                     double* out_cov,
                                     int* out_trans,
                                     Point* out_ring_center = nullptr);

    struct ScaledTplCache;
    Image hit_hp_;
    Image miss_hp_;
    double hit_tpl_scale_ = 1.0;
    double miss_tpl_scale_ = 1.0;
    const ReticleClassifierAI* reticle_ai_ = nullptr;
    std::shared_ptr<ScaledTplCache> tpl_cache_;
};

} // namespace petit
