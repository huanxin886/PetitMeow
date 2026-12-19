#include "petit/perception/onnx/fish_fusion.hpp"

#include <algorithm>
#include <cmath>
#include <numeric>

#include "petit/common/math/geometry.hpp"
#include "petit/illuminant.hpp"
#include "petit/perception/onnx/ops.hpp"

namespace petit {
namespace {

double box_water_ratio(const FishDetection& det, const ImageView& water_mask) {
    if (water_mask.empty() || water_mask.channels() != 1) {
        return 1.0;
    }
    const int x0 = std::clamp(static_cast<int>(std::floor(det.x1)), 0, water_mask.width());
    const int y0 = std::clamp(static_cast<int>(std::floor(det.y1)), 0, water_mask.height());
    const int x1 = std::clamp(static_cast<int>(std::ceil(det.x2)), 0, water_mask.width());
    const int y1 = std::clamp(static_cast<int>(std::ceil(det.y2)), 0, water_mask.height());
    if (x1 <= x0 || y1 <= y0) {
        return 0.0;
    }
    const int on = count_nonzero(water_mask, {x0, y0, x1 - x0, y1 - y0});
    return static_cast<double>(on) / static_cast<double>((x1 - x0) * (y1 - y0));
}

} // namespace

std::vector<float> preprocess_fish_letterbox(const ImageView& bgr,
                                             int input_size,
                                             LetterboxInfo& out_info,
                                             Image* out_letterbox_bgr) {
    out_info = {};
    out_info.input_size = input_size;
    std::vector<float> tensor;
    perception::onnx::LetterboxGeometry geom{};
    if (!perception::onnx::letterbox_bgr_to_nchw_into(
            bgr, input_size, input_size, tensor, &geom,
            /*optional_roi=*/nullptr, /*max_scale=*/0.0, /*lut=*/nullptr, /*mask_opts=*/nullptr,
            0, 0, 0, 0, /*use_area_when_downscale=*/true, out_letterbox_bgr)) {
        return {};
    }
    out_info.resized_w = geom.resized_w;
    out_info.resized_h = geom.resized_h;
    out_info.pad_x = geom.pad_x;
    out_info.pad_y = geom.pad_y;
    out_info.scale = geom.scale;
    out_info.src_w = geom.src_w;
    out_info.src_h = geom.src_h;
    return tensor;
}

std::vector<int> nms_boxes(const std::vector<FishDetection>& boxes, double iou_threshold) {
    std::vector<int> order(boxes.size());
    std::iota(order.begin(), order.end(), 0);
    std::sort(order.begin(), order.end(), [&](int a, int b) {
        return boxes[static_cast<std::size_t>(a)].score > boxes[static_cast<std::size_t>(b)].score;
    });
    std::vector<int> keep;
    std::vector<std::uint8_t> suppressed(boxes.size(), 0);
    for (std::size_t i = 0; i < order.size(); ++i) {
        const int idx = order[i];
        if (suppressed[static_cast<std::size_t>(idx)] != 0) continue;
        keep.push_back(idx);
        for (std::size_t j = i + 1; j < order.size(); ++j) {
            const int other = order[j];
            if (suppressed[static_cast<std::size_t>(other)] != 0) continue;
            if (common::box_iou(boxes[static_cast<std::size_t>(idx)],
                                boxes[static_cast<std::size_t>(other)]) > iou_threshold) {
                suppressed[static_cast<std::size_t>(other)] = 1;
            }
        }
    }
    return keep;
}

std::vector<FishDetection> decode_yolo_fish_output(const RawYoloTensor& tensor,
                                                   const LetterboxInfo& info,
                                                   double conf_threshold,
                                                   double nms_iou,
                                                   int fish_class_id) {
    std::vector<FishDetection> out;
    if (tensor.dim0 < 1 || tensor.dim1 <= 0 || tensor.dim2 <= 0 || info.scale <= 1e-9 ||
        info.src_w <= 0 || info.src_h <= 0) {
        return out;
    }
    const auto needed = static_cast<std::size_t>(tensor.dim1) * static_cast<std::size_t>(tensor.dim2);
    if (tensor.data.size() < needed) {
        return out;
    }

    if (tensor.dim2 == 6) {
        for (int i = 0; i < tensor.dim1; ++i) {
            const float* row = tensor.data.data() + static_cast<std::size_t>(i) * 6u;
            const double sc = static_cast<double>(row[4]);
            const int cls = static_cast<int>(std::lround(row[5]));
            if (sc < conf_threshold || cls != fish_class_id) continue;
            FishDetection d{};
            d.x1 = std::clamp((row[0] - info.pad_x) / info.scale, 0.0, static_cast<double>(info.src_w - 1));
            d.y1 = std::clamp((row[1] - info.pad_y) / info.scale, 0.0, static_cast<double>(info.src_h - 1));
            d.x2 = std::clamp((row[2] - info.pad_x) / info.scale, 0.0, static_cast<double>(info.src_w - 1));
            d.y2 = std::clamp((row[3] - info.pad_y) / info.scale, 0.0, static_cast<double>(info.src_h - 1));
            d.score = sc;
            d.class_id = fish_class_id;
            if (d.x2 > d.x1 && d.y2 > d.y1) out.push_back(d);
        }
        return out;
    }

    perception::onnx::LetterboxGeometry geom{};
    geom.input_w = info.input_size;
    geom.input_h = info.input_size;
    geom.resized_w = info.resized_w;
    geom.resized_h = info.resized_h;
    geom.pad_x = info.pad_x;
    geom.pad_y = info.pad_y;
    geom.scale = info.scale;
    geom.src_w = info.src_w;
    geom.src_h = info.src_h;
    geom.clip_w = info.src_w - 1;
    geom.clip_h = info.src_h - 1;

    const int64_t shape_arr[3] = {tensor.dim0, tensor.dim1, tensor.dim2};
    const int exp_cls = (tensor.dim1 >= 5 && tensor.dim1 <= 16 && (tensor.dim2 > tensor.dim1 || tensor.dim2 < 5))
                            ? (tensor.dim1 - 4)
                            : 0;
    const auto boxes = perception::onnx::decode_yolo_ultralytics(
        tensor.data.data(), shape_arr, geom, static_cast<float>(conf_threshold), nms_iou, exp_cls, {}, false);
    out.reserve(boxes.size());
    for (const auto& b : boxes) {
        if (b.class_id != fish_class_id) continue;
        out.push_back(FishDetection{b.x1, b.y1, b.x2, b.y2, static_cast<double>(b.score), b.class_id});
    }
    return out;
}

void mask_hud_for_fish_detect(Image& bgr_frame, const CoordMapper& mapper) {
    if (bgr_frame.empty() || bgr_frame.channels() < 3) return;
    const int w = bgr_frame.width();
    const int h = bgr_frame.height();
    const double s = std::max(0.25, mapper.scale());
    const Rect safe = mapper.safe_rect();
    const int c = bgr_frame.channels();

    auto zero_rect = [&](int x0, int y0, int x1_incl, int y1_incl) {
        const int cx0 = std::clamp(x0, 0, w - 1);
        const int cy0 = std::clamp(y0, 0, h - 1);
        const int cx1 = std::clamp(x1_incl, -1, w - 1);
        const int cy1 = std::clamp(y1_incl, -1, h - 1);
        if (cx1 < cx0 || cy1 < cy0) return;
        const int span_bytes = (cx1 - cx0 + 1) * c;
        for (int y = cy0; y <= cy1; ++y) {
            std::fill_n(bgr_frame.ptr(cx0, y), span_bytes, std::uint8_t{0});
        }
    };

    zero_rect(0, safe.bottom() - static_cast<int>(std::lround((720.0 - 405.0) * s)),
              safe.x + static_cast<int>(std::lround(390.0 * s)), h - 1);
    zero_rect(safe.right() - static_cast<int>(std::lround((1280.0 - 960.0) * s)),
              safe.bottom() - static_cast<int>(std::lround((720.0 - 520.0) * s)), w - 1, h - 1);
    zero_rect(safe.right() - static_cast<int>(std::lround((1280.0 - 1035.0) * s)),
              safe.bottom() - static_cast<int>(std::lround((720.0 - 445.0) * s)), w - 1, h - 1);
}

FishDetector::FishDetector(std::shared_ptr<IFishInferenceEngine> engine) : engine_(std::move(engine)) {}
void FishDetector::set_engine(std::shared_ptr<IFishInferenceEngine> engine) { engine_ = std::move(engine); }
bool FishDetector::available() const { return engine_ != nullptr && engine_->is_loaded(); }

std::vector<FishDetection> FishDetector::detect(const ImageView& frame,
                                                const CoordMapper& mapper,
                                                const FishDetectOptions& opts) const {
    if (!available() || frame.empty() || frame.channels() < 3) return {};
    LetterboxInfo info{};
    const auto input = preprocess_fish_letterbox(frame, kInputSize, info);
    if (input.empty()) return {};
    auto pred = engine_->run(input, kInputSize, kInputSize);
    if (!pred.ok()) return {};
    auto decoded = decode_yolo_fish_output(pred.value, info, opts.conf_threshold, opts.nms_iou, opts.fish_class_id);
    if (decoded.empty()) return {};

    const double s = std::max(0.25, mapper.scale());
    const Rect safe = mapper.safe_rect();
    const Rect valid_roi = mapper.roi("fish_detect").clamped(frame.width(), frame.height());
    const double max_side = opts.max_box_side_720 * s;
    const double min_area = opts.min_box_area_720 * s * s;
    const int hud_bl_x1 = safe.x + static_cast<int>(std::lround(390.0 * s));
    const int hud_bl_y0 = safe.bottom() - static_cast<int>(std::lround((720.0 - 405.0) * s));
    const int hud_br_x0 = safe.right() - static_cast<int>(std::lround((1280.0 - 960.0) * s));
    const int hud_br_y0 = safe.bottom() - static_cast<int>(std::lround((720.0 - 520.0) * s));
    const int hud_cast_x0 = safe.right() - static_cast<int>(std::lround((1280.0 - 1035.0) * s));
    const int hud_cast_y0 = safe.bottom() - static_cast<int>(std::lround((720.0 - 445.0) * s));

    Image dilated_water;
    const bool use_water = !opts.water_mask.empty() && opts.water_mask.channels() == 1 &&
                           opts.water_mask.width() == frame.width() && opts.water_mask.height() == frame.height();
    if (use_water) {
        const int kd = std::max(1, (static_cast<int>(std::lround(opts.water_dilate_px * s)) | 1));
        dilated_water = dilate_binary(opts.water_mask, make_rect_kernel(kd, kd).view(), 1);
    }

    std::vector<FishDetection> filtered;
    for (const FishDetection& d : decoded) {
        if (std::max(d.width(), d.height()) > max_side || d.area() < min_area) continue;
        const Point ctr = d.center();
        if (opts.respect_fish_detect_roi &&
            (ctr.x < valid_roi.x || ctr.x >= valid_roi.right() || ctr.y < valid_roi.y || ctr.y >= valid_roi.bottom())) {
            continue;
        }
        if ((ctr.x <= hud_bl_x1 && ctr.y >= hud_bl_y0) ||
            (ctr.x >= hud_br_x0 && ctr.y >= hud_br_y0) ||
            (ctr.x >= hud_cast_x0 && ctr.y >= hud_cast_y0)) {
            continue;
        }
        if (use_water) {
            const Rect box_r = Rect{static_cast<int>(std::floor(d.x1)), static_cast<int>(std::floor(d.y1)),
                                    std::max(1, static_cast<int>(std::ceil(d.width()))),
                                    std::max(1, static_cast<int>(std::ceil(d.height())))}
                                   .clamped(frame.width(), frame.height());
            if (box_r.empty()) continue;
            if (static_cast<double>(count_nonzero(dilated_water.view(), box_r)) / static_cast<double>(box_r.area()) <
                opts.min_water_ratio) {
                continue;
            }
        }
        filtered.push_back(d);
    }
    return filtered;
}

std::vector<FishDetection> detect_fish_onnx_fused(const ImageView& frame,
                                                  const CoordMapper& mapper,
                                                  const FishDetector* fallback_detector,
                                                  const FishOnnxFusionOptions& opts) {
    if (frame.empty() || frame.channels() < 3 || fallback_detector == nullptr || !fallback_detector->available()) {
        return {};
    }
    const double s = std::max(0.25, mapper.scale());
    const bool has_water = !opts.water_mask.empty() && opts.water_mask.channels() == 1 &&
                           opts.water_mask.width() == frame.width() && opts.water_mask.height() == frame.height();
    if (has_water && count_nonzero(opts.water_mask) < static_cast<int>(std::lround(opts.min_water_area_720 * s * s))) {
        return {};
    }

    Image prep_owned;
    ImageView input_view = frame;
    if (opts.normalize_strong_sunset) {
        const IlluminantEstimate est = estimate_scene_illuminant(frame);
        if (est.is_strong_sunset) {
            prep_owned = normalize_gray_world_bgr(frame, &est, 2.8);
            input_view = prep_owned.view();
        }
    }
    if (opts.mask_hud) {
        if (prep_owned.empty()) prep_owned = to_bgr24(frame);
        mask_hud_for_fish_detect(prep_owned, mapper);
        input_view = prep_owned.view();
    }

    FishDetectOptions fopts{};
    fopts.conf_threshold = opts.conf_threshold;
    fopts.nms_iou = opts.nms_iou;
    fopts.fish_class_id = opts.fish_class_id;
    fopts.max_box_side_720 = opts.max_side_720;
    fopts.min_box_area_720 = opts.min_area_720;
    fopts.min_water_ratio = 0.0;
    fopts.respect_fish_detect_roi = (opts.max_y_720 <= 585);
    const auto raw = fallback_detector->detect(input_view, mapper, fopts);
    if (raw.empty()) return {};

    Image dilated_water;
    ImageView water_check = opts.water_mask;
    if (has_water && opts.water_pad_px_720 > 0) {
        const int sw = std::max(80, frame.width() / 4);
        const int sh = std::max(45, frame.height() / 4);
        const Image small_w = resize(opts.water_mask, sw, sh, InterpMode::Nearest);
        const int rk = std::clamp(static_cast<int>(std::lround(opts.water_pad_px_720 * s / 4.0)) * 2 + 1, 3, 15);
        dilated_water = resize(dilate_binary(small_w.view(), make_rect_kernel(rk, rk).view()).view(),
                               frame.width(), frame.height(), InterpMode::Nearest);
        water_check = dilated_water.view();
    }

    const Rect safe = mapper.safe_rect();
    const double min_y = static_cast<double>(safe.y) + opts.min_y_720 * s;
    const double max_y = static_cast<double>(safe.y) + opts.max_y_720 * s;
    const double min_x = static_cast<double>(safe.x) + opts.margin_x_720 * s;
    const double max_x = static_cast<double>(safe.right()) - opts.margin_x_720 * s;
    const double max_side = opts.max_side_720 * s;
    const double min_area = opts.min_area_720 * s * s;
    const double ex_rx = std::max(1.0, opts.exclude_rx_720 * s);
    const double ex_ry = std::max(1.0, opts.exclude_ry_720 * s);

    std::vector<FishDetection> filtered;
    for (const auto& d : raw) {
        if (d.score < opts.conf_threshold) continue;
        if (opts.fish_class_id >= 0 && d.class_id != opts.fish_class_id) continue;
        if (d.width() <= 0.0 || d.height() <= 0.0) continue;
        if (std::max(d.width(), d.height()) > max_side || d.area() < min_area) continue;
        const double cx = (d.x1 + d.x2) * 0.5;
        const double cy = (d.y1 + d.y2) * 0.5;
        if (cy < min_y || cy > max_y || cx < min_x || cx > max_x) continue;
        if (opts.exclude_xy.has_value()) {
            const double nx = (cx - opts.exclude_xy->x) / ex_rx;
            const double ny = (cy - opts.exclude_xy->y) / ex_ry;
            if (nx * nx + ny * ny <= 1.0) continue;
        }
        if (has_water && opts.min_box_water_ratio > 0.0 && box_water_ratio(d, water_check) < opts.min_box_water_ratio) {
            continue;
        }
        filtered.push_back(d);
    }
    if (filtered.size() <= 1u) return filtered;
    const auto keep = nms_boxes(filtered, opts.nms_iou);
    std::vector<FishDetection> final_out;
    final_out.reserve(keep.size());
    for (int idx : keep) final_out.push_back(filtered[static_cast<std::size_t>(idx)]);
    return final_out;
}

} // namespace petit
