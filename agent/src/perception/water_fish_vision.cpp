#include "petit/water_vision.hpp"
#include "water_internal.hpp"

#include <algorithm>
#include <cmath>
#include <cstdint>
#include <vector>

#include "petit/coastal_contour.hpp"
#include "petit/perception/onnx/ep_policy.hpp"

namespace petit {

using namespace water_detail;

namespace {

bool in_exclude_ellipse(double cx, double cy, const std::optional<Point>& ex, double rx, double ry) {
    if (!ex.has_value()) return false;
    const double nx = (cx - ex->x) / std::max(1.0, rx);
    const double ny = (cy - ex->y) / std::max(1.0, ry);
    return (nx * nx + ny * ny) <= 1.0;
}

void push_or_merge_shadow(std::vector<FishShadow>& list, FishShadow cand, double merge_dist_px) {
    for (auto& existing : list) {
        const double d = std::hypot(existing.cx - cand.cx, existing.cy - cand.cy);
        if (d <= merge_dist_px) {
            if (cand.is_gold) {
                existing.is_gold = true;
                existing.quality = FishQuality::Golden;
            }
            if (cand.score > existing.score) {
                existing.score = cand.score;
                existing.peak_contrast = std::max(existing.peak_contrast, cand.peak_contrast);
                existing.area_px_720 = std::max(existing.area_px_720, cand.area_px_720);
                if (!existing.is_gold) {
                    existing.quality = classify_fish_quality(existing);
                }
            }
            return;
        }
    }
    cand.quality = classify_fish_quality(cand);
    list.push_back(std::move(cand));
}

struct SafeFrameGeom {
    double rx = 1.0;
    double ry = 1.0;
    double frame_s = 1.0;
    double safe_x0 = 0.0;
    double safe_y0 = 0.0;
    double safe_x1 = 0.0;
    double safe_y1 = 0.0;
    Point player_pt{};
};

SafeFrameGeom compute_safe_frame_geom(const ImageView& frame_bgr,
                                      const CoordMapper& mapper,
                                      double player_y_720 = 410.0) {
    SafeFrameGeom g{};
    const double fw = static_cast<double>(std::max(1, frame_bgr.width()));
    const double fh = static_cast<double>(std::max(1, frame_bgr.height()));
    const double mfw = static_cast<double>(std::max(1, mapper.frame_width()));
    const double mfh = static_cast<double>(std::max(1, mapper.frame_height()));
    const Rect safe = mapper.safe_rect();
    const double ui_s = std::max(0.25, mapper.scale());

    g.rx = fw / mfw;
    g.ry = fh / mfh;
    g.frame_s = std::max(0.25, ui_s * g.ry);
    g.safe_x0 = std::clamp(static_cast<double>(safe.x) * g.rx, 0.0, fw);
    g.safe_y0 = std::clamp(static_cast<double>(safe.y) * g.ry, 0.0, fh);
    g.safe_x1 = std::clamp(static_cast<double>(safe.right()) * g.rx, g.safe_x0, fw);
    g.safe_y1 = std::clamp(static_cast<double>(safe.bottom()) * g.ry, g.safe_y0, fh);
    const double px = (static_cast<double>(safe.x) + static_cast<double>(safe.w) * 0.5) * g.rx;
    const double py = (static_cast<double>(safe.y) + player_y_720 * ui_s) * g.ry;
    g.player_pt = {
        std::clamp(static_cast<int>(std::lround(px)), 0, std::max(0, frame_bgr.width() - 1)),
        std::clamp(static_cast<int>(std::lround(py)), 0, std::max(0, frame_bgr.height() - 1)),
    };
    return g;
}

// 将整帧/海面紧致 ROI letterbox YOLOv8n (fish_det.onnx) 检出框叠加 HUD/码头/浅滩沙滩排斥/角色区/exclude_xy/6px 水域硬门禁。
std::vector<FishShadow> detect_fish_via_onnx_primary(const ImageView& frame_bgr,
                                                     const CoordMapper& mapper,
                                                     const FishDetectorOnnx& fish_onnx,
                                                     const ImageView& water_mask_small,
                                                     const ImageView& pier_mask_small,
                                                     std::optional<Point> exclude_xy,
                                                     std::string_view target_quality,
                                                     double min_y_720,
                                                     double max_y_720,
                                                     double water_tol_px_720,
                                                     bool strict_water_inside,
                                                     bool bazaar_layout,
                                                     double player_y_720,
                                                     double conf_fish = 0.18,
                                                     double conf_gold = 0.24,
                                                     const ImageView& exclusion_mask_small = {},
                                                     bool pond_circular_joystick = false) {
    if (water_mask_small.empty() || water_mask_small.channels() != 1) {
        return {};
    }
    const int min_water_small = bazaar_layout ? 150 : area_from_720(2500);
    if (count_nonzero(water_mask_small) < min_water_small) {
        return {};
    }

    FishRoiPreprocessOptions roi_opts{};
    roi_opts.suppress_non_water = !bazaar_layout;
    roi_opts.mask_dilate_small_px = 2;
    roi_opts.suppress_blend = 0.72;
    roi_opts.pad_px_720 = 36;
    roi_opts.min_ocean_ratio = bazaar_layout ? 0.005 : 0.015;
    roi_opts.max_scale_720 = 0.72;

    bool infer_ok = false;
    const auto boxes = fish_onnx.detect_with_ocean_mask(
        frame_bgr,
        water_mask_small,
        pier_mask_small,
        conf_fish,
        conf_gold,
        /*nms_iou=*/0.45,
        /*fallback_full_frame=*/true,
        roi_opts,
        /*out_used_roi=*/nullptr,
        &infer_ok);
    if (!infer_ok) {
        // 仅记录真实 ORT 推理异常；严禁在正常 0 鱼帧回退 CV，避免浅滩/岸边噪声误报。
        perception::onnx::ModelDiagnostics::instance().report_model_error(
            "fish_det",
            ErrorCode::ModelInferFailed,
            "FishDetectorOnnx::detect_with_ocean_mask ORT inference failed (no CV fallback)");
        return {};
    }
    if (boxes.empty()) {
        return {};
    }

    return filter_onnx_fish_boxes(frame_bgr, mapper, boxes, water_mask_small, pier_mask_small,
                                  exclude_xy, target_quality, min_y_720, max_y_720,
                                  water_tol_px_720, strict_water_inside, bazaar_layout, player_y_720,
                                  exclusion_mask_small, pond_circular_joystick);
}

// 从水域掩膜副本中扣除单通道排斥掩膜（自动对齐尺寸），不修改入参。
Image subtract_exclusion_from_water(const ImageView& water_mask, const ImageView& exclusion_mask) {
    Image out = Image::from_view(water_mask);
    if (out.empty() || out.channels() != 1 || exclusion_mask.empty() || exclusion_mask.channels() != 1) {
        return out;
    }
    Image excl_owned;
    ImageView ev = exclusion_mask;
    if (ev.width() != out.width() || ev.height() != out.height()) {
        excl_owned = resize(exclusion_mask, out.width(), out.height(), InterpMode::Nearest);
        ev = excl_owned.view();
    }
    for (int y = 0; y < out.height(); ++y) {
        const std::uint8_t* er = ev.row(y);
        std::uint8_t* wr = out.row(y);
        for (int x = 0; x < out.width(); ++x) {
            if (er[x] != 0) wr[x] = 0;
        }
    }
    return out;
}

bool hits_exclusion_box(const Rect& box,
                        int frame_w,
                        int frame_h,
                        const ImageView& exclusion_mask_small) {
    if (exclusion_mask_small.empty() || exclusion_mask_small.channels() != 1 ||
        frame_w <= 0 || frame_h <= 0 || box.w <= 0 || box.h <= 0) {
        return false;
    }
    const int ew = exclusion_mask_small.width();
    const int eh = exclusion_mask_small.height();
    const double fcx = static_cast<double>(box.x) + static_cast<double>(box.w) * 0.5;
    const double fcy = static_cast<double>(box.y) + static_cast<double>(box.h) * 0.5;
    const int ecx = std::clamp(static_cast<int>(std::lround(fcx * ew / frame_w)), 0, ew - 1);
    const int ecy = std::clamp(static_cast<int>(std::lround(fcy * eh / frame_h)), 0, eh - 1);
    if (exclusion_mask_small.row(ecy)[ecx] != 0) {
        return true;
    }
    int hits = 0;
    for (int gy = 0; gy < 3; ++gy) {
        const double sy = static_cast<double>(box.y) + (0.20 + 0.30 * gy) * static_cast<double>(box.h);
        const int ey = std::clamp(static_cast<int>(std::lround(sy * eh / frame_h)), 0, eh - 1);
        const std::uint8_t* erow = exclusion_mask_small.row(ey);
        for (int gx = 0; gx < 3; ++gx) {
            const double sx = static_cast<double>(box.x) + (0.20 + 0.30 * gx) * static_cast<double>(box.w);
            const int ex = std::clamp(static_cast<int>(std::lround(sx * ew / frame_w)), 0, ew - 1);
            if (erow[ex] != 0) ++hits;
        }
    }
    return hits >= 3;
}

} // namespace

FishWaterGateDetail evaluate_fish_water_gate(const FishDetBox& b,
                                             int frame_w,
                                             int frame_h,
                                             double frame_s,
                                             const ImageView& water_mask_small,
                                             const ImageView& pier_mask_small,
                                             const std::vector<float>* dist_to_water_small,
                                             double water_tol_px_720,
                                             bool strict_water_inside,
                                             bool bazaar_layout,
                                             const ImageView& exclusion_mask_small) {
    FishWaterGateDetail out{};
    if (frame_w <= 0 || frame_h <= 0 || water_mask_small.empty() || water_mask_small.channels() != 1) {
        return out;
    }
    const double bw = b.x2 - b.x1;
    const double bh = b.y2 - b.y1;
    if (bw <= 1.0 || bh <= 1.0) {
        return out;
    }
    const double s = std::max(0.25, frame_s);
    const double fcx = 0.5 * (b.x1 + b.x2);
    const double fcy = 0.5 * (b.y1 + b.y2);

    const int mw = water_mask_small.width();
    const int mh = water_mask_small.height();
    const bool has_pier = !pier_mask_small.empty() && pier_mask_small.channels() == 1;
    const bool has_exclusion =
        !bazaar_layout && !exclusion_mask_small.empty() && exclusion_mask_small.channels() == 1;

    // 1. 木码头硬剔除：中心落入码头，或鱼框 3x3 网格内有 >=3 点压在木板/桩柱区域，直接拒绝。
    if (has_pier) {
        const int pw = pier_mask_small.width();
        const int ph = pier_mask_small.height();
        const int pcx = std::clamp(static_cast<int>(std::lround(fcx * pw / frame_w)), 0, pw - 1);
        const int pcy = std::clamp(static_cast<int>(std::lround(fcy * ph / frame_h)), 0, ph - 1);
        if (pier_mask_small.row(pcy)[pcx] != 0) {
            out.pier_hits = 9;
            return out;
        }
        int pier_hits = 0;
        for (int gy = 0; gy < 3; ++gy) {
            const double sy = b.y1 + (0.20 + 0.30 * gy) * bh;
            const int py = std::clamp(static_cast<int>(std::lround(sy * ph / frame_h)), 0, ph - 1);
            const std::uint8_t* prow = pier_mask_small.row(py);
            for (int gx = 0; gx < 3; ++gx) {
                const double sx = b.x1 + (0.20 + 0.30 * gx) * bw;
                const int px = std::clamp(static_cast<int>(std::lround(sx * pw / frame_w)), 0, pw - 1);
                if (prow[px] != 0) ++pier_hits;
            }
        }
        out.pier_hits = pier_hits;
        if (pier_hits >= 3) {
            return out;
        }
    }

    // 1b. 海钓浅滩/沙滩硬排斥门禁（早于 water_tol_px_720 与 rescued_hollow_in_water）：
    //     浅滩和沙滩上不会生成鱼，中心命中或 3x3 网格 >=3 点压在浅滩/沙滩上直接一票否决。
    if (has_exclusion) {
        const int ew = exclusion_mask_small.width();
        const int eh = exclusion_mask_small.height();
        const int ecx = std::clamp(static_cast<int>(std::lround(fcx * ew / frame_w)), 0, ew - 1);
        const int ecy = std::clamp(static_cast<int>(std::lround(fcy * eh / frame_h)), 0, eh - 1);
        if (exclusion_mask_small.row(ecy)[ecx] != 0) {
            out.exclusion_hits = 9;
            out.rejected_by_exclusion = true;
            return out;
        }
        int excl_hits = 0;
        for (int gy = 0; gy < 3; ++gy) {
            const double sy = b.y1 + (0.20 + 0.30 * gy) * bh;
            const int ey = std::clamp(static_cast<int>(std::lround(sy * eh / frame_h)), 0, eh - 1);
            const std::uint8_t* erow = exclusion_mask_small.row(ey);
            for (int gx = 0; gx < 3; ++gx) {
                const double sx = b.x1 + (0.20 + 0.30 * gx) * bw;
                const int ex = std::clamp(static_cast<int>(std::lround(sx * ew / frame_w)), 0, ew - 1);
                if (erow[ex] != 0) ++excl_hits;
            }
        }
        out.exclusion_hits = excl_hits;
        if (excl_hits >= 3) {
            out.rejected_by_exclusion = true;
            return out;
        }
    }

    // 2. 中心水域状态与精确 L2 到水距离（换算回 720p 像素尺度）。
    const int wx = std::clamp(static_cast<int>(std::lround(fcx * mw / frame_w)), 0, mw - 1);
    const int wy = std::clamp(static_cast<int>(std::lround(fcy * mh / frame_h)), 0, mh - 1);
    out.center_in_water = (water_mask_small.row(wy)[wx] != 0);

    std::vector<float> owned_dist;
    const std::vector<float>* dist_ptr = dist_to_water_small;
    if (!out.center_in_water && (dist_ptr == nullptr || dist_ptr->size() != static_cast<std::size_t>(mw * mh))) {
        owned_dist = compute_edt_l2(water_mask_small);
        dist_ptr = &owned_dist;
    }
    if (!out.center_in_water && dist_ptr != nullptr && dist_ptr->size() == static_cast<std::size_t>(mw * mh)) {
        const double px_per_sx = static_cast<double>(frame_w) / static_cast<double>(std::max(1, mw));
        const double px_per_sy = static_cast<double>(frame_h) / static_cast<double>(std::max(1, mh));
        const double avg_px_per_small = 0.5 * (px_per_sx + px_per_sy);
        const float d_small = (*dist_ptr)[static_cast<std::size_t>(wy * mw + wx)];
        out.center_dist_px_720 = (static_cast<double>(d_small) * avg_px_per_small) / s;
    }

    // 3. 3x3 内部网格 + 外环 8 点 + 4 正交方向采样（区分四面环水描边挖洞真鱼与单侧邻海岸上暗斑）。
    if (!bazaar_layout) {
        for (int gy = 0; gy < 3; ++gy) {
            const double sy = b.y1 + (0.20 + 0.30 * gy) * bh;
            const int my = std::clamp(static_cast<int>(std::lround(sy * mh / frame_h)), 0, mh - 1);
            const std::uint8_t* wrow = water_mask_small.row(my);
            for (int gx = 0; gx < 3; ++gx) {
                const double sx = b.x1 + (0.20 + 0.30 * gx) * bw;
                const int mx = std::clamp(static_cast<int>(std::lround(sx * mw / frame_w)), 0, mw - 1);
                if (wrow[mx] != 0) ++out.interior_hits;
            }
        }
        const double pad = 10.0 * s;
        const double rx[3] = {b.x1 - pad, fcx, b.x2 + pad};
        const double ry[3] = {b.y1 - pad, fcy, b.y2 + pad};
        for (int gy = 0; gy < 3; ++gy) {
            for (int gx = 0; gx < 3; ++gx) {
                if (gx == 1 && gy == 1) continue;
                const int mx = std::clamp(static_cast<int>(std::lround(rx[gx] * mw / frame_w)), 0, mw - 1);
                const int my = std::clamp(static_cast<int>(std::lround(ry[gy] * mh / frame_h)), 0, mh - 1);
                if (water_mask_small.row(my)[mx] != 0) {
                    ++out.ring_hits;
                    if (gx == 1 || gy == 1) {
                        ++out.cardinal_ring_hits;
                    }
                }
            }
        }
    }

    // 仅当鱼框四面被海水环绕（外环 >=6/8 且上下左右至少 3 侧为水、中心距水 <= max(tol+6, 12)px）
    // 且未触碰浅滩/沙滩排斥区时才认定为海面内部描边挖洞，严禁把浅滩/沙滩误报救活。
    const double hollow_max_dist_720 = std::max(water_tol_px_720 + 6.0, 12.0);
    out.rescued_hollow_in_water =
        (!bazaar_layout && out.exclusion_hits == 0 && out.ring_hits >= 6 && out.cardinal_ring_hits >= 3 &&
         out.center_dist_px_720 <= hollow_max_dist_720);

    if (strict_water_inside) {
        if (!out.center_in_water && !out.rescued_hollow_in_water) {
            return out;
        }
    } else {
        if (!out.center_in_water && out.center_dist_px_720 > std::max(0.0, water_tol_px_720) &&
            !out.rescued_hollow_in_water) {
            return out;
        }
    }

    if (bazaar_layout) {
        out.passed = true;
        return out;
    }

    if (out.rescued_hollow_in_water) {
        out.passed = true;
        return out;
    }

    if (out.center_in_water) {
        // 中心已在真海面内：3x3 至少 4/9 落水，或紧贴浅蓝水线过渡带且外环半数以上为海面。
        out.passed = (out.interior_hits >= 4) ||
                     (out.interior_hits >= 3 && out.ring_hits >= 4) ||
                     (b.score >= 0.48 && out.interior_hits >= 2 && out.ring_hits >= 4);
        return out;
    }

    // 中心不在纯海面内但边缘已触碰浅滩/沙滩排斥区时，禁止 6px 容差放行浅滩边线暗斑。
    if (out.exclusion_hits > 0) {
        out.rejected_by_exclusion = true;
        return out;
    }

    // 中心落在水线外 0..water_tol_px_720 量化过渡带内：要求鱼框内部 >=4/9 且外环 >=4/8 为海面，
    // 放行紧压水线边缘的真鱼影，彻底拦截仅有边角蹭到水线的岸上湿沙暗斑与礁石。
    out.passed = (out.interior_hits >= 4 && out.ring_hits >= 4);
    return out;
}

std::vector<FishShadow> filter_onnx_fish_boxes(const ImageView& frame_bgr,
                                               const CoordMapper& mapper,
                                               const std::vector<FishDetBox>& boxes,
                                               const ImageView& water_mask_small,
                                               const ImageView& pier_mask_small,
                                               std::optional<Point> exclude_xy,
                                               std::string_view target_quality,
                                               double min_y_720,
                                               double max_y_720,
                                               double water_tol_px_720,
                                               bool strict_water_inside,
                                               bool bazaar_layout,
                                               double player_y_720,
                                               const ImageView& exclusion_mask_small,
                                               bool pond_circular_joystick) {
    std::vector<FishShadow> out;
    if (boxes.empty() || frame_bgr.empty() || water_mask_small.empty() || water_mask_small.channels() != 1) {
        return out;
    }
    const int min_water_small = bazaar_layout ? 150 : area_from_720(2500);
    if (count_nonzero(water_mask_small) < min_water_small) {
        return out;
    }

    const SafeFrameGeom geom = compute_safe_frame_geom(frame_bgr, mapper, player_y_720);
    const int fw = frame_bgr.width();
    const int fh = frame_bgr.height();
    const Image hud_valid = pond_circular_joystick
                                ? build_pond_hud_valid_mask_small(kWorkW, kWorkH, &mapper)
                                : build_hud_valid_mask_small(kWorkW, kWorkH, bazaar_layout, &mapper);

    const std::vector<float> dist_to_water = compute_edt_l2(water_mask_small);

    const double min_y = geom.safe_y0 + min_y_720 * geom.frame_s;
    const double max_y = geom.safe_y0 + max_y_720 * geom.frame_s;
    const double min_x = geom.safe_x0 + 12.0 * geom.frame_s;
    const double max_x = geom.safe_x1 - 12.0 * geom.frame_s;

    for (const auto& b : boxes) {
        const double bw = b.x2 - b.x1;
        const double bh = b.y2 - b.y1;
        if (bw <= 1.0 || bh <= 1.0) continue;
        const double fcx = 0.5 * (b.x1 + b.x2);
        const double fcy = 0.5 * (b.y1 + b.y2);
        if (fcy < min_y || fcy > max_y || fcx < min_x || fcx > max_x) {
            continue;
        }

        // 1. 20:9 / safe_insets 精确 HUD 遮罩剔除。
        const int hx = std::clamp(static_cast<int>(std::lround(fcx * kWorkW / std::max(1, fw))), 0, kWorkW - 1);
        const int hy = std::clamp(static_cast<int>(std::lround(fcy * kWorkH / std::max(1, fh))), 0, kWorkH - 1);
        if (hud_valid.row(hy)[hx] == 0) {
            continue;
        }

        // 2 & 3. 木码头硬剔除 + 浅滩/沙滩排斥硬门禁 + 6px 水域硬门禁（与 evaluate_fish_water_gate 保持单一实现源）。
        const FishWaterGateDetail gate = evaluate_fish_water_gate(
            b, fw, fh, geom.frame_s, water_mask_small, pier_mask_small,
            &dist_to_water, water_tol_px_720, strict_water_inside, bazaar_layout,
            exclusion_mask_small);
        if (!gate.passed) {
            continue;
        }

        // 4. 角色本体误检剔除：仅在中心不位于开阔海面且非四面环水时过滤角色头身区域，
        //    绝不误删游到角色正前方水中的真实近岸鱼影（如 (635,395)）。
        if (std::abs(fcx - geom.player_pt.x) <= 28.0 * geom.frame_s &&
            fcy >= (geom.player_pt.y - 72.0 * geom.frame_s) &&
            fcy <= (geom.player_pt.y + 24.0 * geom.frame_s) &&
            (!gate.center_in_water || gate.interior_hits < 5) && !gate.rescued_hollow_in_water) {
            continue;
        }

        // 5. exclude_xy 椭圆剔除（防刚取消点位或活动准星自检）。
        if (in_exclude_ellipse(fcx, fcy, exclude_xy, 78.0 * geom.frame_s, 54.0 * geom.frame_s)) {
            continue;
        }

        FishShadow fs{};
        fs.cx = static_cast<int>(std::lround(fcx));
        fs.cy = static_cast<int>(std::lround(fcy));
        fs.box = {static_cast<int>(std::floor(b.x1)),
                  static_cast<int>(std::floor(b.y1)),
                  std::max(1, static_cast<int>(std::ceil(bw))),
                  std::max(1, static_cast<int>(std::ceil(bh)))};
        // 椭圆鱼影面积 ≈ bw * bh * 0.55，再归一化至 720p。
        fs.area_px_720 = std::max(
            1, static_cast<int>(std::lround((bw * bh * 0.55) / (geom.frame_s * geom.frame_s))));
        fs.score = b.score;
        fs.peak_contrast = b.score * 100.0;
        fs.is_gold = b.is_gold;
        fs.from_onnx = true;
        fs.branch = b.is_gold ? "ai_gold" : "ai_fish";
        fs.quality = classify_fish_quality(fs);
        out.push_back(std::move(fs));
    }

    std::erase_if(out, [&](const FishShadow& f) { return !matches_target_quality(f, target_quality); });
    sort_fish_shadows(out, geom.player_pt, target_quality);
    return out;
}

Rect compute_aim_local_crop_rect(Point anchor_xy,
                                 int frame_w,
                                 int frame_h,
                                 double frame_s,
                                 double window_px_720) {
    if (frame_w <= 0 || frame_h <= 0) {
        return {};
    }
    const double s = std::max(0.25, frame_s);
    const double win_720 = std::clamp(window_px_720, 160.0, 520.0);
    const int win_w = std::clamp(static_cast<int>(std::lround(win_720 * s)), 64, frame_w);
    const int win_h = std::clamp(static_cast<int>(std::lround(win_720 * s)), 64, frame_h);
    const int cx = std::clamp(anchor_xy.x, 0, frame_w - 1);
    const int cy = std::clamp(anchor_xy.y, 0, frame_h - 1);

    int x0 = cx - win_w / 2;
    int y0 = cy - win_h / 2;
    x0 = std::clamp(x0, 0, std::max(0, frame_w - win_w));
    y0 = std::clamp(y0, 0, std::max(0, frame_h - win_h));
    return Rect{x0, y0, win_w, win_h}.clamped(frame_w, frame_h);
}

bool is_point_near_local_crop_edge(Point pt,
                                   const Rect& crop_roi,
                                   int frame_w,
                                   int frame_h,
                                   double frame_s,
                                   double margin_px_720) {
    if (crop_roi.empty() || frame_w <= 0 || frame_h <= 0) {
        return true;
    }
    const double margin = std::max(8.0, margin_px_720 * std::max(0.25, frame_s));
    const bool near_left = (crop_roi.x > 0) && (static_cast<double>(pt.x - crop_roi.x) < margin);
    const bool near_right = (crop_roi.right() < frame_w) && (static_cast<double>(crop_roi.right() - pt.x) < margin);
    const bool near_top = (crop_roi.y > 0) && (static_cast<double>(pt.y - crop_roi.y) < margin);
    const bool near_bottom = (crop_roi.bottom() < frame_h) && (static_cast<double>(crop_roi.bottom() - pt.y) < margin);
    return near_left || near_right || near_top || near_bottom;
}

std::vector<FishShadow> detect_fish_shadows_in_local_crop(const ImageView& frame_bgr,
                                                          const CoordMapper& mapper,
                                                          const Rect& crop_roi,
                                                          const OceanSegmentResult& ocean,
                                                          const FishDetectorOnnx& fish_onnx,
                                                          const ImageView& pier_mask_small,
                                                          std::optional<Point> exclude_xy,
                                                          std::string_view target_quality,
                                                          double water_tol_px_720,
                                                          const LocalFishCropFilterOptions* filter_opts) {
    if (frame_bgr.empty() || frame_bgr.channels() < 3 || !fish_onnx.ready()) {
        return {};
    }
    const Rect roi = crop_roi.clamped(frame_bgr.width(), frame_bgr.height());
    if (roi.w < 32 || roi.h < 32) {
        return {};
    }

    const LocalFishCropFilterOptions opts = (filter_opts != nullptr) ? *filter_opts : LocalFishCropFilterOptions{};

    Image combined_water;
    ImageView water_gate = ocean.mask_small.view();
    if (!opts.bypass_ocean_cyan_fallback && !ocean.from_onnx && !ocean.used_tidal_branch) {
        combined_water = segment_fish_water_candidates(
            frame_bgr, &ocean, &mapper, opts.non_fish_exclusion_mask);
        water_gate = combined_water.view();
    } else if (!opts.non_fish_exclusion_mask.empty() && !water_gate.empty()) {
        combined_water = subtract_exclusion_from_water(water_gate, opts.non_fish_exclusion_mask);
        water_gate = combined_water.view();
    }
    if (water_gate.empty() || water_gate.channels() != 1) {
        return {};
    }

    FishRoiPreprocessOptions roi_opts{};
    roi_opts.suppress_non_water = true;
    roi_opts.mask_dilate_small_px = 2;
    roi_opts.suppress_blend = 0.72;
    // 保持局部裁窗内鱼影在 YOLOv8n 输入中的尺度与训练分布 (0.50..0.62) 对齐，避免 300x300 过度放大掉检。
    roi_opts.max_scale_720 = 0.60;

    const auto boxes = fish_onnx.detect_in_roi(
        frame_bgr, roi, opts.conf_fish, opts.conf_gold, /*nms_iou=*/0.45,
        water_gate, pier_mask_small, roi_opts);
    if (boxes.empty()) {
        return {};
    }
    auto out = filter_onnx_fish_boxes(frame_bgr, mapper, boxes, water_gate, pier_mask_small,
                                      exclude_xy, target_quality,
                                      opts.min_y_720, opts.max_y_720,
                                      water_tol_px_720, opts.strict_water_inside,
                                      opts.bazaar_layout, opts.player_y_720,
                                      opts.non_fish_exclusion_mask,
                                      opts.pond_circular_joystick);
    if (!opts.route_exclusion_mask.empty() && opts.route_exclusion_mask.channels() == 1 && !out.empty()) {
        const int fw = std::max(1, frame_bgr.width());
        const int fh = std::max(1, frame_bgr.height());
        auto sample_mask_at = [&](const ImageView& m, double fx, double fy) -> bool {
            if (m.empty() || m.channels() != 1) return false;
            const int mx = std::clamp(
                static_cast<int>(std::lround(fx * static_cast<double>(m.width()) / static_cast<double>(fw))),
                0, m.width() - 1);
            const int my = std::clamp(
                static_cast<int>(std::lround(fy * static_cast<double>(m.height()) / static_cast<double>(fh))),
                0, m.height() - 1);
            return m.row(my)[mx] != 0;
        };
        std::erase_if(out, [&](const FishShadow& f) {
            return sample_mask_at(opts.route_exclusion_mask, f.cx, f.cy) &&
                   !sample_mask_at(water_gate, f.cx, f.cy);
        });
    }
    return out;
}

FishQuality classify_fish_quality(const FishShadow& fish) {
    if (fish.is_gold) return FishQuality::Golden;
    // 以 is_gold + area_px 排序；此处按 720p 归一化面积映射 #19 体型档位。
    if (fish.area_px_720 >= 420) return FishQuality::Large;
    if (fish.area_px_720 >= 180) return FishQuality::Medium;
    return FishQuality::Small;
}

bool matches_target_quality(const FishShadow& fish, std::string_view target_quality) {
    if (target_quality.empty() || target_quality == "all" || target_quality == "gold_priority") {
        return true;
    }
    if (target_quality == "golden" || target_quality == "gold_only") {
        return fish.is_gold || fish.quality == FishQuality::Golden;
    }
    const FishQuality q = classify_fish_quality(fish);
    if (target_quality == "small") return q == FishQuality::Small;
    if (target_quality == "medium") return q == FishQuality::Medium;
    if (target_quality == "large") return q == FishQuality::Large;
    return true;
}

void sort_inland_fish_shadows(std::vector<FishShadow>& list,
                              const Point& player_pt,
                              std::string_view target_quality,
                              double scale) {
    const double inv_s = 1.0 / std::max(0.25, scale);
    const bool gold_first = (target_quality == "gold_priority" || target_quality == "golden" ||
                             target_quality == "gold_only");
    std::sort(list.begin(), list.end(), [&](const FishShadow& a, const FishShadow& b) {
        if (gold_first && a.is_gold != b.is_gold) {
            return a.is_gold > b.is_gold;
        }
        const double da = std::hypot(static_cast<double>(a.cx - player_pt.x),
                                     static_cast<double>(a.cy - player_pt.y)) *
                          inv_s;
        const double db = std::hypot(static_cast<double>(b.cx - player_pt.x),
                                     static_cast<double>(b.cy - player_pt.y)) *
                          inv_s;
        const double sa = da - static_cast<double>(a.cy) * inv_s * kInlandBottomFirstYWeight;
        const double sb = db - static_cast<double>(b.cy) * inv_s * kInlandBottomFirstYWeight;
        if (std::abs(sa - sb) > 1e-6) {
            return sa < sb;
        }
        return da < db;
    });
}

void sort_fish_shadows(std::vector<FishShadow>& list,
                       const Point& player_pt,
                       std::string_view target_quality) {
    const bool gold_first = (target_quality == "gold_priority" || target_quality == "golden" ||
                             target_quality == "gold_only");
    std::sort(list.begin(), list.end(), [&](const FishShadow& a, const FishShadow& b) {
        if (gold_first && a.is_gold != b.is_gold) {
            return a.is_gold > b.is_gold;
        }
        // dist_to_player - min(area_px, 1800) * 0.04
        const double ka = std::hypot(a.cx - player_pt.x, a.cy - player_pt.y) -
                          std::min(a.area_px_720, 1800) * 0.04;
        const double kb = std::hypot(b.cx - player_pt.x, b.cy - player_pt.y) -
                          std::min(b.area_px_720, 1800) * 0.04;
        return ka < kb;
    });
}

std::vector<FishShadow> merge_fish_shadows(std::vector<FishShadow> primary,
                                           const std::vector<FishDetection>& onnx_dets,
                                           double dist_px,
                                           double scale) {
    const double s = std::max(0.25, scale);
    for (const auto& d : onnx_dets) {
        const Point c = d.center();
        FishShadow fs{};
        fs.cx = c.x;
        fs.cy = c.y;
        fs.box = {static_cast<int>(std::floor(d.x1)),
                  static_cast<int>(std::floor(d.y1)),
                  std::max(1, static_cast<int>(std::ceil(d.width()))),
                  std::max(1, static_cast<int>(std::ceil(d.height())))};
        fs.area_px_720 = static_cast<int>(std::lround(d.area() / (s * s)));
        fs.score = d.score;
        fs.peak_contrast = d.score * 60.0;
        fs.from_onnx = true;
        fs.branch = "onnx";
        push_or_merge_shadow(primary, std::move(fs), dist_px * s);
    }
    return primary;
}

std::vector<FishShadow> detect_fish_shadows(const ImageView& frame_bgr,
                                            const CoordMapper& mapper,
                                            const OceanSegmentResult* cached_ocean,
                                            const FishDetector* fallback_detector,
                                            bool use_onnx,
                                            std::optional<Point> exclude_xy,
                                            std::string_view target_quality,
                                            const FishDetectorOnnx* fish_onnx,
                                            const ImageView& pier_mask_small,
                                            const ImageView& exclusion_mask_small) {
    std::vector<FishShadow> out;
    if (frame_bgr.empty() || frame_bgr.channels() < 3) return out;

    OceanSegmentResult owned;
    const OceanSegmentResult& ocean =
        cached_ocean ? *cached_ocean : (owned = segment_open_ocean(frame_bgr, &mapper));

    // 主检测路径：使用海面紧致 ROI letterbox YOLOv8n (fish_det.onnx)，严格受纯海面掩膜与浅滩/沙滩排斥硬门禁约束，
    // 浅滩和沙滩上不会生成鱼影，命中排斥区一律判定无鱼。
    if (use_onnx && fish_onnx != nullptr && fish_onnx->ready()) {
        Image combined_water;
        ImageView water_gate = ocean.mask_small.view();
        if (!ocean.from_onnx && !ocean.used_tidal_branch) {
            combined_water = segment_fish_water_candidates(frame_bgr, &ocean, &mapper, exclusion_mask_small);
            water_gate = combined_water.view();
        } else if (!exclusion_mask_small.empty() && !water_gate.empty()) {
            combined_water = subtract_exclusion_from_water(water_gate, exclusion_mask_small);
            water_gate = combined_water.view();
        }
        return detect_fish_via_onnx_primary(frame_bgr, mapper, *fish_onnx, water_gate, pier_mask_small,
                                            exclude_xy, target_quality,
                                            /*min_y_720=*/55.0, /*max_y_720=*/585.0,
                                            /*water_tol_px_720=*/6.0, /*strict_water_inside=*/false,
                                            /*bazaar_layout=*/false, /*player_y_720=*/410.0,
                                            /*conf_fish=*/0.18, /*conf_gold=*/0.24,
                                            exclusion_mask_small);
    }

    Image fish_water = (ocean.from_onnx || ocean.used_tidal_branch)
                           ? subtract_exclusion_from_water(ocean.mask_small.view(), exclusion_mask_small)
                           : segment_fish_water_candidates(frame_bgr, &ocean, &mapper, exclusion_mask_small);
    if (count_nonzero(fish_water.view()) < 150) {
        return out;
    }

    // 在 320x180 掩膜归一化背景下执行多分支鱼影检测（主暗鱼 / 中性暗鱼 / 金边鱼 / 黄昏 / 暗夜亮青）。
    const Image small = resize(to_bgr24(frame_bgr).view(), kWorkW, kWorkH, InterpMode::Area);
    const Image hsv = bgr_to_hsv(small.view());
    // 距岸 >= 8px (720p -> 2px small)，并剔除已知木码头与浅滩/沙滩排斥区域。
    Image inner_water = erode_binary(fish_water.view(), make_rect_kernel(5, 5).view());
    auto clear_mask_from_inner = [&](const ImageView& m) {
        if (m.empty() || m.channels() != 1) return;
        Image m_owned;
        ImageView mv = m;
        if (mv.width() != kWorkW || mv.height() != kWorkH) {
            m_owned = resize(m, kWorkW, kWorkH, InterpMode::Nearest);
            mv = m_owned.view();
        }
        for (int y = 0; y < kWorkH; ++y) {
            const std::uint8_t* mr = mv.row(y);
            std::uint8_t* ir = inner_water.row(y);
            for (int x = 0; x < kWorkW; ++x) {
                if (mr[x] != 0) ir[x] = 0;
            }
        }
    };
    clear_mask_from_inner(pier_mask_small);
    clear_mask_from_inner(exclusion_mask_small);
    const std::size_t n = kWorkW * kWorkH;
    std::vector<float> vf(n), gf(n), bf(n), rf(n), hf(n), sf(n);
    for (int y = 0; y < kWorkH; ++y) {
        const std::uint8_t* br = small.row(y);
        const std::uint8_t* hr = hsv.row(y);
        for (int x = 0; x < kWorkW; ++x) {
            const auto idx = static_cast<std::size_t>(y * kWorkW + x);
            bf[idx] = br[x * 3 + 0];
            gf[idx] = br[x * 3 + 1];
            rf[idx] = br[x * 3 + 2];
            hf[idx] = hr[x * 3 + 0];
            sf[idx] = hr[x * 3 + 1];
            vf[idx] = hr[x * 3 + 2];
        }
    }

    const auto bg_v = masked_gaussian_blur(vf, fish_water.view(), kWorkW, kWorkH, 7.5);
    const auto bg_g = masked_gaussian_blur(gf, fish_water.view(), kWorkW, kWorkH, 7.5);
    const auto bg_b = masked_gaussian_blur(bf, fish_water.view(), kWorkW, kWorkH, 7.5);
    const auto bg_r = masked_gaussian_blur(rf, fish_water.view(), kWorkW, kWorkH, 7.5);
    const auto bg_h = masked_gaussian_blur(hf, fish_water.view(), kWorkW, kWorkH, 7.5);
    const auto bg_s = masked_gaussian_blur(sf, fish_water.view(), kWorkW, kWorkH, 7.5);

    double ocean_v_med = ocean.med_v;
    double ocean_r_med = ocean.med_r_over_b;
    // 单模型降级（coastal_seg.onnx 就绪但 fish_det.onnx 缺失）时补齐海面亮度与红蓝比统计，
    // 确保暗夜亮青鱼（ocean_v_med <= 105）与晚霞鱼影（ocean_r_med >= 0.48）纯视觉分支正常触发。
    if (ocean.from_onnx && (ocean_v_med <= 0.0 || ocean_r_med <= 0.0)) {
        compute_mask_color_stats(small.view(), hsv.view(), fish_water.view(), ocean_v_med, ocean_r_med);
    }
    if (ocean_v_med <= 1.0) {
        ocean_v_med = 110.0;
    }
    const double dark_scale = std::clamp(ocean_v_med / 110.0, 0.55, 1.0);

    Image m_dark(kWorkW, kWorkH, 1, 0);
    Image m_neutral(kWorkW, kWorkH, 1, 0);
    Image m_gold(kWorkW, kWorkH, 1, 0);
    Image m_dusk(kWorkW, kWorkH, 1, 0);
    Image m_night_cyan(kWorkW, kWorkH, 1, 0);

    // 基于 safe_rect 映射搜索边界与角色位置，消除 20:9 / safe_insets 坐标偏移。
    const SafeFrameGeom geom = compute_safe_frame_geom(frame_bgr, mapper, 410.0);
    const double fw = static_cast<double>(std::max(1, frame_bgr.width()));
    const double fh = static_cast<double>(std::max(1, frame_bgr.height()));
    const int y0 = std::clamp(static_cast<int>(std::lround((geom.safe_y0 + 105.0 * geom.frame_s) * kWorkH / fh)), 0, kWorkH);
    const int y1 = std::clamp(static_cast<int>(std::lround((geom.safe_y0 + 575.0 * geom.frame_s) * kWorkH / fh)), y0, kWorkH);
    const int x0 = std::clamp(static_cast<int>(std::lround((geom.safe_x0 + 55.0 * geom.frame_s) * kWorkW / fw)), 0, kWorkW);
    const int x1 = std::clamp(static_cast<int>(std::lround((geom.safe_x1 - 55.0 * geom.frame_s) * kWorkW / fw)), x0, kWorkW);
    const int px_s = std::clamp(static_cast<int>(std::lround(geom.player_pt.x * kWorkW / fw)), 0, kWorkW - 1);
    const int py_s = std::clamp(static_cast<int>(std::lround((geom.safe_y0 + 395.0 * geom.frame_s) * kWorkH / fh)), 0, kWorkH - 1);

    for (int y = y0; y < y1; ++y) {
        const std::uint8_t* iwr = inner_water.row(y);
        for (int x = x0; x < x1; ++x) {
            if (iwr[x] == 0) continue;
            const auto idx = static_cast<std::size_t>(y * kWorkW + x);
            const double b = bf[idx], g = gf[idx], r = rf[idx];
            const double h = hf[idx], s = sf[idx], v = vf[idx];
            const double g_drop = bg_g[idx] - g;
            const double v_drop = bg_v[idx] - v;
            const double h_shift = h - bg_h[idx];

            // 主分支：暗色鱼影
            if (g_drop >= 8.5 * dark_scale && g_drop >= 0.17 * bg_g[idx] &&
                v_drop >= 7.0 * dark_scale && h_shift >= 2.2 &&
                h >= 99.0 && h <= 130.0 &&
                (b - g) >= std::max(10.0 * dark_scale, 0.17 * bg_v[idx]) &&
                r >= 2.0 && r <= 0.44 * b) {
                m_dark.row(y)[x] = 255;
            }
            // 辅分支 A：白天中性色暗鱼（覆盖翡翠/浅青水域）
            if (v_drop >= 16.0 * dark_scale && v_drop >= 0.15 * bg_v[idx] &&
                g_drop >= 10.0 * dark_scale && g_drop >= 0.14 * bg_g[idx] &&
                h >= 78.0 && h <= 130.0 && (b - r) >= 18.0 && r <= 0.48 * b) {
                m_neutral.row(y)[x] = 255;
            }
            // 辅分支 B：金边高品质鱼（挖除角色及头顶矩形）
            const bool in_player_box = (x >= px_s - 12 && x <= px_s + 12 && y >= py_s - 36 && y <= py_s + 12);
            if (!in_player_box && h >= 10.0 && h <= 56.0 && s >= 22.0 &&
                v >= std::max(static_cast<double>(bg_v[idx]) + 28.0, 115.0) &&
                (r - b) >= 8.0 && (g - b) >= 12.0) {
                m_gold.row(y)[x] = 255;
            }
            // 辅分支 C：黄昏/晚霞水域鱼影
            if (ocean_r_med >= 0.48) {
                const double s_boost = s - bg_s[idx];
                const double br_boost = (b - r) - (bg_b[idx] - bg_r[idx]);
                if ((s_boost >= 16.0 && br_boost >= 7.0) || (ocean_r_med >= 0.68 && v_drop >= 10.0)) {
                    m_dusk.row(y)[x] = 255;
                }
            }
            // 分支 3：暗夜亮青鱼
            if (ocean_v_med <= 105.0) {
                const double g_rise = g - bg_g[idx];
                const double b_rise = b - bg_b[idx];
                const double r_rise = r - bg_r[idx];
                if (g_rise >= 8.5 && b_rise >= 10.5 && (b_rise + g_rise) >= 22.0 &&
                    r <= 36.0 && r_rise <= 12.0 && h >= 98.0 && h <= 112.0 && s >= 155.0 &&
                    (b - g) >= 22.0 && (b - r) >= 42.0) {
                    m_night_cyan.row(y)[x] = 255;
                }
            }
        }
    }

    const double sx = static_cast<double>(frame_bgr.width()) / kWorkW;
    const double sy = static_cast<double>(frame_bgr.height()) / kWorkH;
    const double ui_s = std::max(0.25, mapper.scale());

    auto collect_branch = [&](const ImageView& raw,
                              const char* name,
                              int min_a720,
                              int max_a720,
                              double min_ring,
                              bool is_gold) {
        const Image grouped = dilate_binary(raw, make_rect_kernel(3, 3).view());
        for (const auto& st : connected_components(grouped.view())) {
            const int raw_px = count_nonzero(raw, {st.x, st.y, st.w, st.h});
            const int a720 = static_cast<int>(std::lround(raw_px * kAreaTo720));
            if (a720 < min_a720 || a720 > max_a720) continue;
            if (ring_water_ratio(fish_water.view(), st, 3) < min_ring) continue;

            double peak = 0.0;
            std::vector<double> rbs, gbs;
            for (int y = st.y; y < st.y + st.h; ++y) {
                for (int x = st.x; x < st.x + st.w; ++x) {
                    if (raw.row(y)[x] == 0) continue;
                    const auto idx = static_cast<std::size_t>(y * kWorkW + x);
                    peak = std::max(peak, std::abs(static_cast<double>(bg_v[idx] - vf[idx])));
                    if (is_gold) {
                        rbs.push_back(rf[idx] - bf[idx]);
                        gbs.push_back(gf[idx] - bf[idx]);
                    }
                }
            }
            if (is_gold && (percentile(std::move(rbs), 90.0) < 22.0 || percentile(std::move(gbs), 90.0) < 28.0)) {
                continue;
            }
            const int cx = static_cast<int>(std::lround((st.x + st.w * 0.5) * sx));
            const int cy = static_cast<int>(std::lround((st.y + st.h * 0.5) * sy));
            if (in_exclude_ellipse(cx, cy, exclude_xy, 78.0 * ui_s, 54.0 * ui_s)) continue;

            FishShadow fs{};
            fs.cx = cx;
            fs.cy = cy;
            fs.box = {static_cast<int>(st.x * sx), static_cast<int>(st.y * sy),
                      std::max(1, static_cast<int>(st.w * sx)), std::max(1, static_cast<int>(st.h * sy))};
            fs.area_px_720 = a720;
            fs.peak_contrast = peak;
            fs.score = std::clamp(peak / 50.0, 0.25, 0.99);
            fs.is_gold = is_gold;
            fs.branch = name;
            push_or_merge_shadow(out, std::move(fs), (is_gold ? 55.0 : 42.0) * ui_s);
        }
    };

    collect_branch(m_dark.view(), "dark", 75, 4500, 0.50, false);
    collect_branch(m_neutral.view(), "neutral", 75, 4500, 0.58, false);
    collect_branch(m_dusk.view(), "dusk", 75, 4500, 0.52, false);
    collect_branch(m_night_cyan.view(), "night_cyan", 90, 3500, 0.80, false);
    collect_branch(m_gold.view(), "gold", 36, 4500, 0.65, true);

    if (use_onnx && fallback_detector != nullptr) {
        const Image up_water = upscale_water_mask(fish_water.view(), frame_bgr.width(), frame_bgr.height());
        FishOnnxFusionOptions fopts{};
        fopts.conf_threshold = 0.40;
        fopts.min_box_water_ratio = 0.30;
        fopts.exclude_xy = exclude_xy;
        fopts.water_mask = up_water.view();
        const auto dets = detect_fish_onnx_fused(frame_bgr, mapper, fallback_detector, fopts);
        out = merge_fish_shadows(std::move(out), dets, 42.0, ui_s);
    }

    if (!exclusion_mask_small.empty() && exclusion_mask_small.channels() == 1) {
        std::erase_if(out, [&](const FishShadow& f) {
            return hits_exclusion_box(f.box, frame_bgr.width(), frame_bgr.height(), exclusion_mask_small);
        });
    }

    std::erase_if(out, [&](const FishShadow& f) { return !matches_target_quality(f, target_quality); });
    sort_fish_shadows(out, geom.player_pt, target_quality);
    return out;
}

InlandWaterLightingInfo classify_inland_water_lighting(const ImageView& frame_bgr,
                                                       const ImageView& water_mask) {
    InlandWaterLightingInfo info{};
    if (frame_bgr.empty() || frame_bgr.channels() < 3 || water_mask.empty() || water_mask.channels() != 1) {
        return info;
    }
    const int fw = frame_bgr.width();
    const int fh = frame_bgr.height();
    const int mw = water_mask.width();
    const int mh = water_mask.height();
    const int fc = frame_bgr.channels();

    double sum_b = 0.0;
    double sum_g = 0.0;
    double sum_r = 0.0;
    int count = 0;

    // 按 2x2 步长采样 water_mask 内部 1/4 像素统计水面平均色。
    for (int y = 0; y < fh; y += 2) {
        const int my = std::clamp(static_cast<int>(static_cast<long long>(y) * mh / fh), 0, mh - 1);
        const std::uint8_t* mrow = water_mask.row(my);
        const std::uint8_t* frow = frame_bgr.row(y);
        for (int x = 0; x < fw; x += 2) {
            const int mx = std::clamp(static_cast<int>(static_cast<long long>(x) * mw / fw), 0, mw - 1);
            if (mrow[mx] == 0) continue;
            const std::uint8_t* p = frow + static_cast<std::size_t>(x) * static_cast<std::size_t>(fc);
            sum_b += static_cast<double>(p[0]);
            sum_g += static_cast<double>(p[1]);
            sum_r += static_cast<double>(p[2]);
            ++count;
        }
    }
    if (count <= 0) {
        return info;
    }
    info.sampled_pixels = count;
    info.mean_b = sum_b / static_cast<double>(count);
    info.mean_g = sum_g / static_cast<double>(count);
    info.mean_r = sum_r / static_cast<double>(count);

    const bool is_warm_sunset = (info.mean_b < info.mean_g * 0.78 && info.mean_b < 72.0 && info.mean_g >= 30.0);
    const bool is_dim_night = (std::max({info.mean_b, info.mean_g, info.mean_r}) < 88.0);
    if (is_warm_sunset) {
        info.lighting = InlandWaterLighting::WarmSunset;
    } else if (is_dim_night) {
        info.lighting = InlandWaterLighting::DimNight;
    }
    return info;
}

Image normalize_inland_water_for_fish_det(const ImageView& frame_bgr,
                                          InlandWaterLighting lighting) {
    if (frame_bgr.empty() || frame_bgr.channels() < 3) {
        return {};
    }
    if (lighting == InlandWaterLighting::Normal) {
        return to_bgr24(frame_bgr);
    }
    const int w = frame_bgr.width();
    const int h = frame_bgr.height();
    const int c = frame_bgr.channels();
    Image out(w, h, PixelFormat::BGR24);
    for (int y = 0; y < h; ++y) {
        const std::uint8_t* srow = frame_bgr.row(y);
        std::uint8_t* drow = out.row(y);
        for (int x = 0; x < w; ++x) {
            const std::uint8_t* sp = srow + static_cast<std::size_t>(x) * static_cast<std::size_t>(c);
            std::uint8_t* dp = drow + static_cast<std::size_t>(x) * 3u;
            const double b = static_cast<double>(sp[0]);
            const double g = static_cast<double>(sp[1]);
            const double r = static_cast<double>(sp[2]);
            if (lighting == InlandWaterLighting::WarmSunset) {
                dp[0] = static_cast<std::uint8_t>(std::clamp(static_cast<int>(std::lround(1.45 * g + 0.25 * b)), 0, 255));
                dp[1] = static_cast<std::uint8_t>(std::clamp(static_cast<int>(std::lround(1.25 * g + 0.15 * b)), 0, 255));
                dp[2] = static_cast<std::uint8_t>(std::clamp(static_cast<int>(std::lround(0.72 * r + 0.15 * b)), 0, 255));
            } else {
                dp[0] = static_cast<std::uint8_t>(std::clamp(static_cast<int>(std::lround(1.42 * b + 14.0)), 0, 255));
                dp[1] = static_cast<std::uint8_t>(std::clamp(static_cast<int>(std::lround(1.42 * g + 14.0)), 0, 255));
                dp[2] = static_cast<std::uint8_t>(std::clamp(static_cast<int>(std::lround(1.42 * r + 14.0)), 0, 255));
            }
        }
    }
    return out;
}

std::vector<FishShadow> detect_inland_pond_fish_shadows(const ImageView& frame_bgr,
                                                        const CoordMapper& mapper,
                                                        const RiverSegmentResult& rv,
                                                        const FishDetectorOnnx* fish_onnx,
                                                        const FishDetector* fallback_detector,
                                                        const InlandPondFishDetectOptions& opts) {
    std::vector<FishShadow> out;
    if (frame_bgr.empty() || frame_bgr.channels() < 3) return out;
    if (rv.mask_small.empty() || count_nonzero(rv.mask_small.view()) < 100) return out;

    const SafeFrameGeom geom = compute_safe_frame_geom(frame_bgr, mapper, 410.0);
    const double ui_s = std::max(0.25, mapper.scale());
    const int fw = frame_bgr.width();
    const int fh = frame_bgr.height();

    auto sample_mask = [&](const ImageView& mask, int x, int y) -> bool {
        if (mask.empty() || mask.channels() != 1 || x < 0 || x >= fw || y < 0 || y >= fh) {
            return false;
        }
        const int mx = std::clamp(static_cast<int>(static_cast<long long>(x) * mask.width() / fw), 0, mask.width() - 1);
        const int my = std::clamp(static_cast<int>(static_cast<long long>(y) * mask.height() / fh), 0, mask.height() - 1);
        return mask.row(my)[mx] != 0;
    };

    // 单次检测内核（支持原图与夕阳/暗夜归一化图复用）。
    auto run_once = [&](const ImageView& src) -> std::vector<FishShadow> {
        if (!opts.fast_water_only && opts.use_onnx && fish_onnx != nullptr && fish_onnx->ready()) {
            return detect_fish_via_onnx_primary(src, mapper, *fish_onnx, rv.mask_small.view(), {},
                                                opts.exclude_xy, opts.target_quality,
                                                opts.min_y_720, opts.max_y_720,
                                                opts.water_tol_px_720, /*strict_water_inside=*/false,
                                                /*bazaar_layout=*/false, /*player_y_720=*/410.0,
                                                opts.conf_fish, opts.conf_gold, {},
                                                /*pond_circular_joystick=*/true);
        }

        std::vector<FishShadow> pass_out;
        const double dfw = static_cast<double>(std::max(1, fw));
        const double dfh = static_cast<double>(std::max(1, fh));
        const int ry0 = std::clamp(static_cast<int>(std::lround((geom.safe_y0 + opts.min_y_720 * geom.frame_s) * kWorkH / dfh)), 0, kWorkH);
        const int ry1 = std::clamp(static_cast<int>(std::lround((geom.safe_y0 + opts.max_y_720 * geom.frame_s) * kWorkH / dfh)), ry0, kWorkH);
        const int rx0 = std::clamp(static_cast<int>(std::lround((geom.safe_x0 + 55.0 * geom.frame_s) * kWorkW / dfw)), 0, kWorkW);
        const int rx1 = std::clamp(static_cast<int>(std::lround((geom.safe_x1 - 55.0 * geom.frame_s) * kWorkW / dfw)), rx0, kWorkW);

        const bool has_yolo = !opts.fast_water_only && opts.use_onnx && (fallback_detector && fallback_detector->available());
        const bool is_green_water = (rv.med_h > 0.0 && rv.med_h < 68.0);
        if (opts.fast_water_only || !(is_green_water && has_yolo)) {
            const Image small = resize(to_bgr24(src).view(), kWorkW, kWorkH, InterpMode::Area);
            const Image hsv = bgr_to_hsv(small.view());
            const Image inner = erode_binary(rv.mask_small.view(), make_rect_kernel(3, 3).view());
            const std::size_t n = kWorkW * kWorkH;
            std::vector<float> gf(n), vf(n), hf(n);
            for (int y = 0; y < kWorkH; ++y) {
                const std::uint8_t* br = small.row(y);
                const std::uint8_t* hr = hsv.row(y);
                for (int x = 0; x < kWorkW; ++x) {
                    const auto idx = static_cast<std::size_t>(y * kWorkW + x);
                    gf[idx] = br[x * 3 + 1];
                    hf[idx] = hr[x * 3 + 0];
                    vf[idx] = hr[x * 3 + 2];
                }
            }
            const auto bg_g = masked_gaussian_blur(gf, rv.mask_small.view(), kWorkW, kWorkH, 6.0);
            const auto bg_h = masked_gaussian_blur(hf, rv.mask_small.view(), kWorkW, kWorkH, 6.0);
            Image m_dark(kWorkW, kWorkH, 1, 0);
            Image m_gold(kWorkW, kWorkH, 1, 0);
            for (int y = ry0; y < ry1; ++y) {
                for (int x = rx0; x < rx1; ++x) {
                    if (inner.row(y)[x] == 0) continue;
                    const auto idx = static_cast<std::size_t>(y * kWorkW + x);
                    const std::uint8_t* bp = small.row(y) + x * 3;
                    const std::uint8_t* hp = hsv.row(y) + x * 3;
                    const double b = bp[0], g = bp[1], r = bp[2];
                    const double h = hp[0], s = hp[1];
                    const double gd = bg_g[idx] - g;
                    const double hs = h - bg_h[idx];
                    if (is_green_water) {
                        if (gd >= 28.0 && gd >= 0.34 * bg_g[idx] && hs >= 8.0 && b / std::max(g, 1.0) >= 0.56) {
                            m_dark.row(y)[x] = 255;
                        }
                    } else {
                        if (gd >= 14.0 && gd >= 0.22 * bg_g[idx] && hs >= 4.0 &&
                            h >= 78.0 && h <= 128.0 && s >= 100.0 && r / std::max(b, 1.0) <= 0.42) {
                            m_dark.row(y)[x] = 255;
                        }
                    }
                    if (h >= 12.0 && h <= 34.0 && s >= 115.0 && (r - b) >= 35.0 && (g - b) >= 16.0) {
                        m_gold.row(y)[x] = 255;
                    }
                }
            }
            const double sx = static_cast<double>(fw) / kWorkW;
            const double sy = static_cast<double>(fh) / kWorkH;
            auto push_m = [&](const ImageView& m, bool gold) {
                const int min_area_720 = opts.fast_water_only ? (gold ? 48 : 90) : (gold ? 36 : 64);
                for (const auto& st : connected_components(m)) {
                    const int a720 = static_cast<int>(std::lround(st.area * kAreaTo720));
                    if (a720 < min_area_720 || a720 > 4500) continue;
                    FishShadow fs{};
                    fs.cx = static_cast<int>(std::lround((st.x + st.w * 0.5) * sx));
                    fs.cy = static_cast<int>(std::lround((st.y + st.h * 0.5) * sy));
                    fs.box = {static_cast<int>(st.x * sx), static_cast<int>(st.y * sy),
                              std::max(1, static_cast<int>(st.w * sx)), std::max(1, static_cast<int>(st.h * sy))};
                    fs.area_px_720 = a720;
                    fs.score = gold ? 0.85 : 0.65;
                    fs.peak_contrast = gold ? 50.0 : 30.0;
                    fs.is_gold = gold;
                    fs.branch = gold ? "pond_gold" : "pond_dark";
                    push_or_merge_shadow(pass_out, std::move(fs), opts.dedup_dist_px_720 * ui_s);
                }
            };
            push_m(m_dark.view(), false);
            push_m(m_gold.view(), true);
        }

        if (has_yolo) {
            const Image up = upscale_water_mask(rv.mask_small.view(), fw, fh);
            FishOnnxFusionOptions fopts{};
            fopts.conf_threshold = opts.conf_fish;
            fopts.min_y_720 = static_cast<int>(std::lround(opts.min_y_720));
            fopts.max_y_720 = static_cast<int>(std::lround(opts.max_y_720));
            fopts.min_box_water_ratio = 0.22;
            fopts.min_water_area_720 = 2500;
            fopts.water_pad_px_720 = static_cast<int>(std::lround(opts.water_tol_px_720));
            fopts.exclude_xy = opts.exclude_xy;
            fopts.water_mask = up.view();
            const auto dets = detect_fish_onnx_fused(src, mapper, fallback_detector, fopts);
            pass_out = merge_fish_shadows(std::move(pass_out), dets, opts.dedup_dist_px_720, ui_s);
        }
        return pass_out;
    };

    out = run_once(frame_bgr);

    // 夕阳暖色与暗夜低照双色归一化二次检测：巡逻/瞄准仅在首检 0 鱼时补跑，确认帧可补跑复核，避免每帧重复双跑 ONNX 拖慢识鱼效率。
    if (!opts.fast_water_only && (out.empty() || opts.confirming)) {
        const InlandWaterLightingInfo light_info = classify_inland_water_lighting(frame_bgr, rv.mask_small.view());
        const bool allow_second_pass = (light_info.lighting != InlandWaterLighting::Normal);
        if (allow_second_pass) {
            const Image norm = normalize_inland_water_for_fish_det(frame_bgr, light_info.lighting);
            if (!norm.empty()) {
                const double dedup_px = opts.dedup_dist_px_720 * ui_s;
                for (auto& fs : run_once(norm.view())) {
                    push_or_merge_shadow(out, std::move(fs), dedup_px);
                }
            }
        }
    }

    // 白线/路基排斥严格绕开 water_mask：仅当目标落在路基掩膜且不在水域内部时才屏蔽，
    // 绝不因水面白色瞄准圈或白波误遮水中鱼影！
    if (!opts.route_exclusion_mask.empty() && opts.route_exclusion_mask.channels() == 1) {
        std::erase_if(out, [&](const FishShadow& f) {
            return sample_mask(opts.route_exclusion_mask, f.cx, f.cy) &&
                   !sample_mask(rv.mask_small.view(), f.cx, f.cy);
        });
    }

    std::erase_if(out, [&](const FishShadow& f) { return !matches_target_quality(f, opts.target_quality); });
    sort_inland_fish_shadows(out, geom.player_pt, opts.target_quality, ui_s);
    return out;
}

std::vector<FishShadow> detect_river_fish_shadows(const ImageView& frame_bgr,
                                                  const CoordMapper& mapper,
                                                  const RiverSegmentResult* cached_river,
                                                  const FishDetector* fallback_detector,
                                                  bool use_onnx,
                                                  std::string_view target_quality,
                                                  const FishDetectorOnnx* fish_onnx,
                                                  bool inland_pond_mode) {
    std::vector<FishShadow> out;
    if (frame_bgr.empty() || frame_bgr.channels() < 3) return out;
    RiverSegmentResult owned;
    const RiverSegmentResult& rv = cached_river ? *cached_river : (owned = segment_river_water(frame_bgr));
    if (rv.mask_small.empty() || count_nonzero(rv.mask_small.view()) < 100) return out;

    if (inland_pond_mode) {
        InlandPondFishDetectOptions popts{};
        popts.use_onnx = use_onnx;
        popts.target_quality = target_quality;
        return detect_inland_pond_fish_shadows(frame_bgr, mapper, rv, fish_onnx, fallback_detector, popts);
    }

    if (use_onnx && fish_onnx != nullptr && fish_onnx->ready()) {
        return detect_fish_via_onnx_primary(frame_bgr, mapper, *fish_onnx, rv.mask_small.view(), {},
                                            std::nullopt, target_quality,
                                            /*min_y_720=*/85.0, /*max_y_720=*/575.0,
                                            /*water_tol_px_720=*/10.0, /*strict_water_inside=*/false,
                                            /*bazaar_layout=*/false, /*player_y_720=*/410.0);
    }

    const SafeFrameGeom geom = compute_safe_frame_geom(frame_bgr, mapper, 410.0);
    const double fw = static_cast<double>(std::max(1, frame_bgr.width()));
    const double fh = static_cast<double>(std::max(1, frame_bgr.height()));
    const int ry0 = std::clamp(static_cast<int>(std::lround((geom.safe_y0 + 95.0 * geom.frame_s) * kWorkH / fh)), 0, kWorkH);
    const int ry1 = std::clamp(static_cast<int>(std::lround((geom.safe_y0 + 575.0 * geom.frame_s) * kWorkH / fh)), ry0, kWorkH);
    const int rx0 = std::clamp(static_cast<int>(std::lround((geom.safe_x0 + 55.0 * geom.frame_s) * kWorkW / fw)), 0, kWorkW);
    const int rx1 = std::clamp(static_cast<int>(std::lround((geom.safe_x1 - 55.0 * geom.frame_s) * kWorkW / fw)), rx0, kWorkW);

    const bool has_yolo = use_onnx && (fallback_detector && fallback_detector->available());
    const bool is_green_water = (rv.med_h > 0.0 && rv.med_h < 68.0);
    const double ui_s = std::max(0.25, mapper.scale());

    if (!(is_green_water && has_yolo)) {
        const Image small = resize(to_bgr24(frame_bgr).view(), kWorkW, kWorkH, InterpMode::Area);
        const Image hsv = bgr_to_hsv(small.view());
        const Image inner = erode_binary(rv.mask_small.view(), make_rect_kernel(3, 3).view());
        const std::size_t n = kWorkW * kWorkH;
        std::vector<float> gf(n), vf(n), hf(n);
        for (int y = 0; y < kWorkH; ++y) {
            const std::uint8_t* br = small.row(y);
            const std::uint8_t* hr = hsv.row(y);
            for (int x = 0; x < kWorkW; ++x) {
                const auto idx = static_cast<std::size_t>(y * kWorkW + x);
                gf[idx] = br[x * 3 + 1];
                hf[idx] = hr[x * 3 + 0];
                vf[idx] = hr[x * 3 + 2];
            }
        }
        const auto bg_g = masked_gaussian_blur(gf, rv.mask_small.view(), kWorkW, kWorkH, 6.0);
        const auto bg_h = masked_gaussian_blur(hf, rv.mask_small.view(), kWorkW, kWorkH, 6.0);
        Image m_dark(kWorkW, kWorkH, 1, 0);
        Image m_gold(kWorkW, kWorkH, 1, 0);
        for (int y = ry0; y < ry1; ++y) {
            for (int x = rx0; x < rx1; ++x) {
                if (inner.row(y)[x] == 0) continue;
                const auto idx = static_cast<std::size_t>(y * kWorkW + x);
                const std::uint8_t* bp = small.row(y) + x * 3;
                const std::uint8_t* hp = hsv.row(y) + x * 3;
                const double b = bp[0], g = bp[1], r = bp[2];
                const double h = hp[0], s = hp[1];
                const double gd = bg_g[idx] - g;
                const double hs = h - bg_h[idx];
                if (is_green_water) {
                    if (gd >= 28.0 && gd >= 0.34 * bg_g[idx] && hs >= 8.0 && b / std::max(g, 1.0) >= 0.56) {
                        m_dark.row(y)[x] = 255;
                    }
                } else {
                    if (gd >= 14.0 && gd >= 0.22 * bg_g[idx] && hs >= 4.0 &&
                        h >= 78.0 && h <= 128.0 && s >= 100.0 && r / std::max(b, 1.0) <= 0.42) {
                        m_dark.row(y)[x] = 255;
                    }
                }
                if (h >= 12.0 && h <= 34.0 && s >= 115.0 && (r - b) >= 35.0 && (g - b) >= 16.0) {
                    m_gold.row(y)[x] = 255;
                }
            }
        }
        const double sx = static_cast<double>(frame_bgr.width()) / kWorkW;
        const double sy = static_cast<double>(frame_bgr.height()) / kWorkH;
        auto push_m = [&](const ImageView& m, bool gold) {
            for (const auto& st : connected_components(m)) {
                const int a720 = static_cast<int>(std::lround(st.area * kAreaTo720));
                if (a720 < (gold ? 36 : 64) || a720 > 4500) continue;
                FishShadow fs{};
                fs.cx = static_cast<int>(std::lround((st.x + st.w * 0.5) * sx));
                fs.cy = static_cast<int>(std::lround((st.y + st.h * 0.5) * sy));
                fs.box = {static_cast<int>(st.x * sx), static_cast<int>(st.y * sy),
                          std::max(1, static_cast<int>(st.w * sx)), std::max(1, static_cast<int>(st.h * sy))};
                fs.area_px_720 = a720;
                fs.score = gold ? 0.85 : 0.65;
                fs.peak_contrast = gold ? 50.0 : 30.0;
                fs.is_gold = gold;
                fs.branch = gold ? "river_gold" : "river_dark";
                push_or_merge_shadow(out, std::move(fs), 42.0 * ui_s);
            }
        };
        push_m(m_dark.view(), false);
        push_m(m_gold.view(), true);
    }

    if (has_yolo) {
        const Image up = upscale_water_mask(rv.mask_small.view(), frame_bgr.width(), frame_bgr.height());
        FishOnnxFusionOptions fopts{};
        fopts.conf_threshold = 0.38;
        fopts.min_y_720 = 95;
        fopts.min_box_water_ratio = 0.22;
        fopts.min_water_area_720 = 3200;
        fopts.water_mask = up.view();
        const auto dets = detect_fish_onnx_fused(frame_bgr, mapper, fallback_detector, fopts);
        out = merge_fish_shadows(std::move(out), dets, 42.0, ui_s);
    }

    std::erase_if(out, [&](const FishShadow& f) { return !matches_target_quality(f, target_quality); });
    sort_fish_shadows(out, geom.player_pt, target_quality);
    return out;
}

std::vector<FishShadow> detect_bazaar_canal_fish(const ImageView& frame_bgr,
                                                 const CoordMapper& mapper,
                                                 const FishDetector* fallback_detector,
                                                 bool use_onnx,
                                                 const FishDetectorOnnx* fish_onnx) {
    std::vector<FishShadow> out;
    if (frame_bgr.empty() || frame_bgr.channels() < 3) return out;
    const Image canal = segment_bazaar_canal(frame_bgr);
    if (count_nonzero(canal.view()) < 150) return out;

    if (use_onnx && fish_onnx != nullptr && fish_onnx->ready()) {
        return detect_fish_via_onnx_primary(frame_bgr, mapper, *fish_onnx, canal.view(), {},
                                            std::nullopt, "all",
                                            /*min_y_720=*/100.0, /*max_y_720=*/600.0,
                                            /*water_tol_px_720=*/0.0, /*strict_water_inside=*/true,
                                            /*bazaar_layout=*/true, /*player_y_720=*/445.0);
    }

    const SafeFrameGeom geom = compute_safe_frame_geom(frame_bgr, mapper, 445.0);
    const double fw = static_cast<double>(std::max(1, frame_bgr.width()));
    const double fh = static_cast<double>(std::max(1, frame_bgr.height()));
    const int by0 = std::clamp(static_cast<int>(std::lround((geom.safe_y0 + 100.0 * geom.frame_s) * kWorkH / fh)), 0, kWorkH);
    const int by1 = std::clamp(static_cast<int>(std::lround((geom.safe_y0 + 600.0 * geom.frame_s) * kWorkH / fh)), by0, kWorkH);
    const int bx0 = std::clamp(static_cast<int>(std::lround((geom.safe_x0 + 50.0 * geom.frame_s) * kWorkW / fw)), 0, kWorkW);
    const int bx1 = std::clamp(static_cast<int>(std::lround((geom.safe_x1 - 50.0 * geom.frame_s) * kWorkW / fw)), bx0, kWorkW);
    const Image small = resize(to_bgr24(frame_bgr).view(), kWorkW, kWorkH, InterpMode::Area);
    const Image hsv = bgr_to_hsv(small.view());

    std::vector<double> floor_v, floor_h;
    for (int y = 0; y < kWorkH; ++y) {
        const std::uint8_t* cr = canal.row(y);
        const std::uint8_t* hr = hsv.row(y);
        for (int x = 0; x < kWorkW; ++x) {
            if (cr[x] == 0) continue;
            const double h = hr[x * 3 + 0], v = hr[x * 3 + 2];
            if (h >= 97.0 && h <= 104.0 && v >= 105.0 && v <= 165.0) {
                floor_h.push_back(h);
                floor_v.push_back(v);
            }
        }
    }
    const double bg_v = floor_v.empty() ? 135.0 : median(std::move(floor_v));
    const double water_h = floor_h.empty() ? 101.0 : median(std::move(floor_h));

    Image m_dark(kWorkW, kWorkH, 1, 0);
    Image m_gold(kWorkW, kWorkH, 1, 0);
    for (int y = by0; y < by1; ++y) {
        const std::uint8_t* cr = canal.row(y);
        const std::uint8_t* br = small.row(y);
        const std::uint8_t* hr = hsv.row(y);
        for (int x = bx0; x < bx1; ++x) {
            if (cr[x] == 0) continue;
            const int b = br[x * 3 + 0], g = br[x * 3 + 1], r = br[x * 3 + 2];
            const int h = hr[x * 3 + 0], s = hr[x * 3 + 1], v = hr[x * 3 + 2];
            // 剔除亮黄玩家头顶名牌。
            if (r >= 185 && g >= 185 && b <= 175) continue;
            const double v_drop = bg_v - v;
            const double h_teal = water_h - h;
            if (v_drop >= 14.0 && h_teal >= 1.0 && h_teal <= 6.0 && s >= 195 && r <= 18) {
                m_dark.row(y)[x] = 255;
            }
            if (h >= 24 && h <= 56 && s >= 24 && s <= 105 && v >= std::max(bg_v + 24.0, 145.0) &&
                (r - b) >= 8 && (g - b) >= 12) {
                m_gold.row(y)[x] = 255;
            }
        }
    }
    const double sx = static_cast<double>(frame_bgr.width()) / kWorkW;
    const double sy = static_cast<double>(frame_bgr.height()) / kWorkH;
    const double ui_s = std::max(0.25, mapper.scale());
    auto push_c = [&](const ImageView& m, bool gold) {
        for (const auto& st : connected_components(m)) {
            const int a720 = static_cast<int>(std::lround(st.area * kAreaTo720));
            if (a720 < 55 || a720 > 4500) continue;
            FishShadow fs{};
            fs.cx = static_cast<int>(std::lround((st.x + st.w * 0.5) * sx));
            fs.cy = static_cast<int>(std::lround((st.y + st.h * 0.5) * sy));
            fs.box = {static_cast<int>(st.x * sx), static_cast<int>(st.y * sy),
                      std::max(1, static_cast<int>(st.w * sx)), std::max(1, static_cast<int>(st.h * sy))};
            fs.area_px_720 = a720;
            fs.is_gold = gold;
            fs.score = gold ? 0.85 : 0.70;
            fs.peak_contrast = 28.0;
            fs.branch = gold ? "bazaar_gold" : "bazaar_dark";
            push_or_merge_shadow(out, std::move(fs), 42.0 * ui_s);
        }
    };
    push_c(m_dark.view(), false);
    push_c(m_gold.view(), true);

    if (use_onnx && fallback_detector != nullptr) {
        const Image up = upscale_water_mask(canal.view(), frame_bgr.width(), frame_bgr.height());
        FishOnnxFusionOptions fopts{};
        fopts.conf_threshold = 0.40;
        fopts.min_box_water_ratio = 0.25;
        fopts.water_mask = up.view();
        const auto dets = detect_fish_onnx_fused(frame_bgr, mapper, fallback_detector, fopts);
        out = merge_fish_shadows(std::move(out), dets, 42.0, ui_s);
    }
    sort_fish_shadows(out, geom.player_pt, "all");
    return out;
}

} // namespace petit
