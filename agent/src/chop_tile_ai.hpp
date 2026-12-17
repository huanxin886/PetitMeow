#pragma once

#include <cstddef>
#include <cstdint>
#include <filesystem>
#include <optional>
#include <string>
#include <string_view>
#include <utility>
#include <vector>

#include "petit/coord_mapper.hpp"
#include "petit/image.hpp"
#include "petit/ort_session.hpp"
#include "petit/resource_resolver.hpp"
#include "petit/types.hpp"

namespace petit {

// ---- 砍树点 3 类语义分割模型（chop_tile_seg.onnx / chop_tile_seg_int8.onnx, [1,3,288,480] -> [1,3,288,480]） ----
// 对齐上游 #739 (0eccefd2)：
// - class 0: background（草地、树冠、石砖、木崖、黄草等）
// - class 1: chop_tile（原始沙土路砍树站点，tile_thr=0.50，双线性上采样至原图尺寸，不依赖游戏日照设置）
// - class 2: tilled_soil（耕种土路辅助类，soil_thr=0.45，最近邻上采样）

struct ChopTileSegResult {
    Image tile_mask;          // out_w x out_h 二值砍树点掩膜 (0/255)
    int tile_px = 0;          // tile_mask 非零像素数
    Image soil_mask;          // out_w x out_h 二值耕种土路掩膜 (0/255，可选)
    int soil_px = 0;          // soil_mask 非零像素数
    int src_width = 0;
    int src_height = 0;
    int grid_width = 0;
    int grid_height = 0;
    bool from_onnx = false;
};

class ChopTileSegmenterAI {
public:
    static constexpr int kInputW = 480;
    static constexpr int kInputH = 288;
    static constexpr int kNumClasses = 3;
    static constexpr double kDefaultTileThr = 0.50;
    static constexpr double kDefaultSoilThr = 0.45;

    bool load(const std::filesystem::path& model_path,
              int intra_threads = 1,
              std::string* err_out = nullptr);
    // 通过 ResourceResolver 解析 tree/chop_tile_seg[_int8].onnx，按 auto/显式精度与回退链加载。
    bool load_from_resolver(const ResourceResolver& resolver,
                            std::string_view precision_pref = "auto",
                            int intra_threads = 1,
                            std::vector<std::string>* diag_warnings = nullptr,
                            std::string* resolved_filename_out = nullptr);
    void reset() noexcept { session_.reset(); }
    bool ready() const noexcept { return session_.loaded(); }
    int intra_threads() const noexcept { return session_.intra_threads(); }

    // out_w/out_h <= 0 时自动输出与输入帧同尺寸的掩膜。
    std::optional<ChopTileSegResult> segment(const ImageView& bgr_frame,
                                             int out_w = 0,
                                             int out_h = 0,
                                             double tile_thr = kDefaultTileThr,
                                             double soil_thr = kDefaultSoilThr,
                                             bool mask_hud_and_player = true,
                                             const CoordMapper* mapper = nullptr) const;

    // 离线预处理与后处理辅助函数（零 ORT 依赖，便于纯 CPU 单测验证）。
    static std::vector<float> preprocess_frame(const ImageView& bgr_frame,
                                               int input_w = kInputW,
                                               int input_h = kInputH);
    static void apply_chop_hud_and_player_mask(Image& mask, const CoordMapper* mapper = nullptr);
    static std::optional<ChopTileSegResult> postprocess_logits(const float* logits,
                                                               int grid_w,
                                                               int grid_h,
                                                               int out_w,
                                                               int out_h,
                                                               double tile_thr = kDefaultTileThr,
                                                               double soil_thr = kDefaultSoilThr,
                                                               bool mask_hud_and_player = true,
                                                               const CoordMapper* mapper = nullptr);

private:
    OrtSession session_;
    std::string input_tensor_name_ = "input";
};

// ---- 树冠遮挡半块砍树点提取与两帧复核追踪（对齐上游 #739 _trusted_tiles） ----

struct ChopTileThresholds {
    static constexpr int kTaskMinAreaPx720 = 1200;
    static constexpr int kTaskPartialMinAreaPx720 = 450;
    static constexpr int kTaskPartialMinSidePx720 = 22;
    static constexpr double kTaskPartialMinFill = 0.45;
    static constexpr double kTaskPartialMaxDy720 = 80.0;
    static constexpr double kTaskMaxBoxW720 = 130.0;
    static constexpr double kTaskMaxBoxH720 = 100.0;
    static constexpr double kTaskSideDxMin720 = 45.0;
    static constexpr double kTaskSideDxMax720 = 170.0;
    static constexpr int kSeenTileMinHits = 2;
    static constexpr double kLegNearPx720 = 100.0;
    static constexpr int kLegMinInlierRows = 14;
    static constexpr double kLegInlierPx720 = 7.0;
};

struct ChopTileCandidate {
    int side = 0;            // -1 左侧，+1 右侧（相对前进方向 heading）
    Point center{};          // 原图像素坐标
    double along_720 = 0.0;  // 沿 heading 方向相对脚下位移（720p 归一化像素，前正后负）
    double across_720 = 0.0; // 垂直 heading 方向相对脚下位移（720p 归一化像素，左负右正）
    double area_px_720 = 0.0;
    double bbox_w_720 = 0.0;
    double bbox_h_720 = 0.0;
    double fill_ratio = 0.0;
    bool is_partial = false; // 450 <= area_px_720 < 1200 的树冠遮挡半块砖
};

// 从 chop_tile 二值掩膜提取完整砍树点及树冠遮挡露角半块候选。
std::vector<ChopTileCandidate> extract_chop_tile_candidates(const ImageView& tile_mask,
                                                            Point feet,
                                                            double heading,
                                                            double scale);

// 跨帧复核追踪器：完整砖（>=1200 px）直接信任；半块露角砖（450..1199 px）须连续两帧确认（hits >= 2）方允许进站。
class ChopTileTrustTracker {
public:
    void reset() noexcept { seen_.clear(); }

    // step_along_720 / step_across_720 为上一帧到当前帧角色位移在路线坐标系下的投影增量（可传 0）。
    std::vector<ChopTileCandidate> update_and_filter(const std::vector<ChopTileCandidate>& fresh,
                                                     double step_along_720 = 0.0,
                                                     double step_across_720 = 0.0);

    std::size_t tracked_count() const noexcept { return seen_.size(); }

private:
    struct SeenTile {
        int side = 0;
        double pred_along_720 = 0.0;
        double pred_across_720 = 0.0;
        int hits = 1;
        int misses = 0;
    };

    std::vector<SeenTile> seen_;
};

// 从已信任候选中按两侧唯一性选取停步站点（两侧同时命中返回 ambiguous=true）。
struct ChopStationPick {
    bool found = false;
    bool ambiguous = false;
    int side = 0;
    Point station{};
};

ChopStationPick pick_trusted_chop_station(const std::vector<ChopTileCandidate>& trusted,
                                          double max_abs_along_720 = 42.0);

// ---- 拐角脚下白线锚定（对齐上游 #739 _fit_leg LEG_NEAR_PX=100.0） ----
// 经过脚下 LEG_NEAR_PX（100px * scale）以内的白线腿获 +1000.0 优先加分，
// 避免树冠旁 ~200px 处的平行更长白线压过角色脚下被树冠遮挡半截的本腿。

struct CornerLegFit {
    double foot_x = 0.0;   // 在 y = oy 处的交点横坐标
    double slope = 0.0;    // dx / dy
    int inlier_rows = 0;
    double score = 0.0;
    bool near_feet = false;
};

std::optional<CornerLegFit> fit_corner_anchored_leg(const std::vector<std::pair<int, double>>& row_points,
                                                    double ox,
                                                    double oy,
                                                    double scale = 1.0);

} // namespace petit
