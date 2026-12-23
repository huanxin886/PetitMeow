#pragma once

#include <algorithm>
#include <cstddef>
#include <cstdint>
#include <numeric>
#include <span>
#include <vector>

#include "petit/common/math/geometry.hpp"
#include "petit/coord_mapper.hpp"
#include "petit/fish_det_lut.hpp"
#include "petit/image.hpp"
#include "petit/types.hpp"

namespace petit::perception::onnx {

inline constexpr float kInv255 = 1.0f / 255.0f;
inline constexpr std::uint8_t kLetterboxPadU8 = 114u;
inline constexpr float kLetterboxPadFloat = 114.0f * kInv255;

// ============================================================================
// 0. 线程局部 ONNX 推理共享暂存缓冲（零每帧堆分配，供 coastal_ai / chop_tile_ai / chop_viewgen_ai 复用）
// ============================================================================

struct OnnxScratch {
    Image resized_bgr;
    std::vector<float> input_nchw;
    std::vector<float> output_buf;
    std::vector<int64_t> output_shape;

    // 通过空容器 swap 归还堆容量而非仅 clear()，供进程内反注册与空闲内存回收调用。
    void release_memory() noexcept {
        resized_bgr = Image{};
        std::vector<float>().swap(input_nchw);
        std::vector<float>().swap(output_buf);
        std::vector<int64_t>().swap(output_shape);
    }
};

[[nodiscard]] inline OnnxScratch& tls_onnx_scratch() {
    thread_local OnnxScratch scratch;
    return scratch;
}

// ============================================================================
// 1. 统一 BGR/BGRA -> NCHW RGB/255 打包与零分配复用缓冲（ARM64 NEON 向量化）
// ============================================================================

// 将紧凑 BGR24/BGRA32 视图转为 NCHW float32 RGB/255（可选应用 3x256 色彩 LUT），复写 out_buf 零每帧堆分配。
bool pack_bgr_to_nchw_rgb_into(const ImageView& img,
                               std::vector<float>& out_buf,
                               const FishDetLutTable* lut = nullptr);

// 面积加权降采样（复用 common::resize_area_u8 与 scratch_bgr）并打包 NCHW float32。
bool resize_area_and_pack_nchw_into(const ImageView& bgr_frame,
                                    int dst_w,
                                    int dst_h,
                                    Image& scratch_bgr,
                                    std::vector<float>& out_buf);

// ============================================================================
// 2. 统一融合 Letterbox（单套实现覆盖 fish_det 全图/ROI、beachcombing 全图/裁窗与兼容接口）
// ============================================================================

struct LetterboxGeometry {
    int input_w = 0;
    int input_h = 0;
    int resized_w = 0;
    int resized_h = 0;
    int pad_x = 0;
    int pad_y = 0;
    double scale = 1.0;
    int src_w = 0;
    int src_h = 0;
    int roi_x = 0;
    int roi_y = 0;
    int roi_w = 0;
    int roi_h = 0;
    int clip_w = 0;
    int clip_h = 0;
};

struct LetterboxMaskBlendOptions {
    ImageView water_mask_small{};
    ImageView pier_mask_small{};
    int mask_dilate_small_px = 0;
    float suppress_blend = 0.0f;
    int full_src_w = 0;
    int full_src_h = 0;
};

// 融合 Q11 定点双线性缩放 + BGR->RGB/255（或 LUT）+ 可选非水域灰化抑制 + 仅填灰边 114。
// 零中间缩放图堆分配，复用 out_buf；若 out_letterbox_bgr 非空则同步填充 BGR24 画布。
bool letterbox_bgr_to_nchw_into(const ImageView& bgr_frame,
                                int input_w,
                                int input_h,
                                std::vector<float>& out_buf,
                                LetterboxGeometry* out_geom = nullptr,
                                const Rect* optional_roi = nullptr,
                                double max_scale = 0.0,
                                const FishDetLutTable* lut = nullptr,
                                const LetterboxMaskBlendOptions* mask_opts = nullptr,
                                int offset_x = 0,
                                int offset_y = 0,
                                int clip_w = 0,
                                int clip_h = 0,
                                bool use_area_when_downscale = false,
                                Image* out_letterbox_bgr = nullptr);

// ============================================================================
// 3. 统一 YOLO 解码与按类隔离 NMS
// ============================================================================

struct YoloBox {
    double x1 = 0.0;
    double y1 = 0.0;
    double x2 = 0.0;
    double y2 = 0.0;
    float score = 0.0f;
    int class_id = 0;
};

// 解码 Ultralytics YOLOv8/v11 输出（[1, 4+C, N] / [1, N, 4+C] / [4+C, N] / [N, 4+C]）：
// - per_class_conf 非空时按类别查阈值（越界用 default_conf），否则全类共用 default_conf；
// - expected_classes > 0 用于小批量 N 消歧 channels_first；
// - 内部以 float 快速筛除低分锚点，仅对命中候选做坐标逆映射与按类 NMS。
std::vector<YoloBox> decode_yolo_ultralytics(const float* raw_output,
                                             std::span<const int64_t> out_shape,
                                             const LetterboxGeometry& geom,
                                             float default_conf,
                                             double nms_iou,
                                             int expected_classes = 0,
                                             std::span<const float> per_class_conf = {},
                                             bool class_aware_nms = true);

// 统一泛型贪心 NMS：按 order_less 排序后执行可选按类隔离抑制，返回保留的原始索引列表（供 ops 与 fish_fusion 共用）。
template <typename BoxT, typename OrderLessFn>
[[nodiscard]] std::vector<int> greedy_nms_indices(std::span<const BoxT> boxes,
                                                  double iou_threshold,
                                                  bool class_aware,
                                                  OrderLessFn&& order_less) {
    if (boxes.empty()) {
        return {};
    }
    std::vector<int> order(boxes.size());
    std::iota(order.begin(), order.end(), 0);
    std::stable_sort(order.begin(), order.end(), [&](int a, int b) {
        return order_less(boxes[static_cast<std::size_t>(a)],
                          boxes[static_cast<std::size_t>(b)]);
    });

    std::vector<int> kept;
    kept.reserve(boxes.size());
    std::vector<std::uint8_t> suppressed(boxes.size(), 0);
    for (std::size_t i = 0; i < order.size(); ++i) {
        const int idx = order[i];
        if (suppressed[static_cast<std::size_t>(idx)] != 0) {
            continue;
        }
        kept.push_back(idx);
        const BoxT& keep_box = boxes[static_cast<std::size_t>(idx)];
        for (std::size_t j = i + 1; j < order.size(); ++j) {
            const int other = order[j];
            if (suppressed[static_cast<std::size_t>(other)] != 0) {
                continue;
            }
            const BoxT& cand_box = boxes[static_cast<std::size_t>(other)];
            if (class_aware && keep_box.class_id != cand_box.class_id) {
                continue;
            }
            if (common::box_iou(keep_box, cand_box) > iou_threshold) {
                suppressed[static_cast<std::size_t>(other)] = 1;
            }
        }
    }
    return kept;
}

// 统一边界框 NMS（复用 greedy_nms_indices，支持按类隔离或跨类抑制）。
std::vector<YoloBox> nms_yolo_boxes(std::vector<YoloBox> candidates,
                                    double iou_threshold,
                                    bool class_aware = true);

// ============================================================================
// 4. 统一分割高速后处理（单精度 logit-gap 零 exp 快路径 + 形态学 + 稀疏行最近邻上采样 + 原生网格 BFS）
// ============================================================================

// 单阈值预计算参数：将 softmax(l)_c >= thr 化为 logit 差值上下界快判，>97% 像素零 exp 调用。
struct SoftmaxThresholdParam {
    float thr = 0.5f;
    float ratio_r = 1.0f;            // (1 - thr) / thr
    float reject_gap = 0.0f;         // lc < m_other - reject_gap => 必小于 thr
    float accept_gap = 0.0f;         // lc > m_other + accept_gap => 必大于等于 thr
    bool always_true = false;
    bool always_false = false;

    static SoftmaxThresholdParam make(double threshold, int num_classes) noexcept;
};

// 3 类语义分割高速阈值解码（输出 class 1 与 class 2 二值掩膜，用于 coastal_seg）。
void softmax_threshold_3c_pair(const float* logits,
                               int grid_w,
                               int grid_h,
                               double thr1,
                               double thr2,
                               Image& out_c1,
                               Image& out_c2);

// 3/4 类语义分割高速阈值解码（输出 class 1/2/3 二值掩膜，用于 inland_seg_v7）。
void softmax_threshold_inland(const float* logits,
                              int grid_w,
                              int grid_h,
                              int num_classes,
                              double wl_thr,
                              double wa_thr,
                              double soil_thr,
                              Image& out_wl,
                              Image& out_wa,
                              Image& out_soil);

// 3 类砍树分割高速解码：直接在原生网格产出滞后状态图 (0=背景, 1=grow, 2=seed) 与耕土二值掩膜。
void softmax_threshold_chop_grid(const float* logits,
                                 int grid_w,
                                 int grid_h,
                                 double seed_thr,
                                 double grow_thr,
                                 double soil_thr,
                                 Image& out_tile_state,
                                 Image& out_soil_grid);

// 5 类视角泛化砍树分割高速解码（0=bg, 1=white_line, 2=water, 3=soil, 4=chop_tile，边界按类序互斥优先）。
void softmax_threshold_viewgen_5c(const float* logits,
                                  int grid_w,
                                  int grid_h,
                                  double white_line_thr,
                                  double water_thr,
                                  double soil_thr,
                                  double tile_thr,
                                  Image& out_wl,
                                  Image& out_water,
                                  Image& out_soil,
                                  Image& out_tile);

// 4 类直接 argmax 分割解码（用于 beach_seg）。
void argmax_4c_grid(const float* logits,
                    int grid_w,
                    int grid_h,
                    Image& out_class_grid);

// 3x3 十字核开运算（对齐 OpenCV 3x3 椭圆核边界行为：腐蚀越界前景，膨胀越界背景）。
Image morph_open_cross3_u8(const ImageView& mask);

// 高速最近邻上采样（预计算 X 查表 + 稀疏全零行跳过 + 重复行 memcpy + 同步计数）。
Image upsample_nearest_u8(const ImageView& src,
                          int out_w,
                          int out_h,
                          int* out_nonzero = nullptr);

// 精确计算最近邻上采样中各网格列/行被复制的次数，用于 O(grid_w*grid_h) 零全图扫描像素统计。
void build_nearest_repeat_weights(int src_w,
                                  int src_h,
                                  int dst_w,
                                  int dst_h,
                                  std::vector<int>& out_rx,
                                  std::vector<int>& out_ry);

// 原生网格 8-连通双阈值滞后补全（输入状态图 0=bg, 1=grow, 2=seed；输出 0/255 二值掩膜）。
Image hysteresis_8conn_from_state_u8(const ImageView& state_grid);

// 原生网格坐标安全区映射与矩形擦除原语（供 chop_tile_ai 与 chop_viewgen_ai 共享）。
[[nodiscard]] Rect map_safe_rect_to_grid(int mask_w,
                                         int mask_h,
                                         int target_ref_w,
                                         int target_ref_h,
                                         const CoordMapper* mapper = nullptr) noexcept;
void zero_rect_u8(Image& mask, int x0, int y0, int x1, int y1) noexcept;
void keep_only_rect_u8(Image& mask, int x0, int y0, int x1, int y1) noexcept;
// 在给定安全区内抹除左上/右上/左下/右下 4 个移动端标准 HUD 区域。
void apply_hud_corners_mask_grid(Image& mask, const Rect& safe) noexcept;

// 砍树 HUD 与角色中心立绘屏蔽（支持原生网格坐标自动映射，零全图拷贝）。
void apply_chop_hud_and_player_mask_grid(Image& mask,
                                         int target_ref_w,
                                         int target_ref_h,
                                         const CoordMapper* mapper = nullptr);

} // namespace petit::perception::onnx
