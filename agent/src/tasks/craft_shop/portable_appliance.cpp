#include "petit/portable_appliance.hpp"

#include <algorithm>
#include <array>
#include <cmath>
#include <cstdint>
#include <string>
#include <utility>
#include <vector>

#include "petit/coastal_ai.hpp"
#include "petit/common/text/ascii_str.hpp"
#include "petit/common/vision/color.hpp"
#include "petit/json_lite.hpp"
#include "petit/network_recovery.hpp"
#include "petit/perception/onnx/backpack_item_recognizer.hpp"
#include "petit/zh_text.hpp"
#include "../task_internal.hpp"

namespace petit {

namespace {

std::string strip_ws_lower_zh(std::string_view sv) {
    return common::to_lower_ascii(common::compact_ascii_ws(to_simplified(sv)));
}

std::string ocr_roi_merged(TaskContext& ctx, const ImageView& frame, const Rect& roi720) {
    if (!ctx.ocr || !ctx.mapper || frame.empty()) return {};
    const Rect roi = detail::map_720(*ctx.mapper, roi720.x, roi720.y, roi720.w, roi720.h);
    if (roi.empty()) return {};
    const auto hits = ctx.ocr->recognize(frame, roi);
    std::string merged;
    for (const auto& h : hits) merged += h.text;
    return merged;
}

bool is_backpack_open_frame(TaskContext& ctx, const ImageView& frame) {
    const std::string header = ocr_roi_merged(ctx, frame, portable_appliance_rois::kBackpackHeaderRoi720);
    const std::string norm = strip_ws_lower_zh(header);
    return common::contains_any(norm, {"背包", "家具", "储物", "bag", "backpack", "furniture"});
}

bool is_furniture_tab_header(TaskContext& ctx, const ImageView& frame) {
    const std::string header = ocr_roi_merged(ctx, frame, portable_appliance_rois::kBackpackHeaderRoi720);
    const std::string norm = strip_ws_lower_zh(header);
    return common::contains_any(norm, {"家具", "furniture"});
}

bool is_cook_interact_prompt(TaskContext& ctx, const ImageView& frame) {
    const std::string txt = ocr_roi_merged(ctx, frame, portable_appliance_rois::kInteractPromptRoi720);
    const std::string norm = strip_ws_lower_zh(txt);
    return common::contains_any(norm, {"烹饪", "做菜", "煮", "烤", "榨汁", "cook", "cooking"});
}

void close_backpack_if_open(TaskContext& ctx) {
    if (!ctx.frames || !ctx.touch || !ctx.clock || !ctx.mapper) return;
    auto cap = ctx.frames->capture();
    if (!cap.ok() || cap.value.empty()) return;
    if (!is_backpack_open_frame(ctx, cap.value.view())) return;
    const Point close_pt = detail::map_pt_720(*ctx.mapper,
                                              portable_appliance_rois::kBackpackCloseBtn720.x,
                                              portable_appliance_rois::kBackpackCloseBtn720.y);
    (void)ctx.touch->click(close_pt.x, close_pt.y);
    ctx.clock->sleep_s(0.4);
}

}  // namespace

ApplianceKind parse_appliance_kind(std::string_view raw) {
    const std::string s = common::to_lower_ascii(common::trim_ascii_view(to_simplified(raw)));
    if (s == "cooking_station" || s == "station" || s == "stove" || s == "烹饪台") {
        return ApplianceKind::CookingStation;
    }
    if (s == "pot" || s == "锅" || s == "煮锅" || s == "露营锅") {
        return ApplianceKind::Pot;
    }
    if (s == "oven" || s == "烤箱" || s == "烤炉") {
        return ApplianceKind::Oven;
    }
    if (s == "juicer" || s == "榨汁机") {
        return ApplianceKind::Juicer;
    }
    return ApplianceKind::Any;
}

std::string_view appliance_kind_name(ApplianceKind kind) {
    switch (kind) {
    case ApplianceKind::CookingStation: return "cooking_station";
    case ApplianceKind::Pot: return "pot";
    case ApplianceKind::Oven: return "oven";
    case ApplianceKind::Juicer: return "juicer";
    case ApplianceKind::Any: return "any";
    }
    return "any";
}

PortableApplianceConfig PortableApplianceConfig::from_json(std::string_view json_text) {
    PortableApplianceConfig cfg{};
    if (json_text.empty()) return cfg;
    auto parsed = parse_json(json_text);
    if (!parsed.ok() || !parsed.value.is_object()) return cfg;
    const auto& o = parsed.value;
    if (const auto* v = o.find("target"); v && v->is_string()) {
        cfg.target = parse_appliance_kind(v->as_string());
    } else if (const auto* v2 = o.find("appliance_kind"); v2 && v2->is_string()) {
        cfg.target = parse_appliance_kind(v2->as_string());
    }
    if (const auto* v = o.find("max_scroll_pages"); v && v->is_number()) {
        cfg.max_scroll_pages = std::clamp(v->as_int(3), 1, 8);
    }
    if (const auto* v = o.find("ui_timeout_s"); v && v->is_number()) {
        cfg.ui_timeout_s = std::clamp(v->as_double(6.0), 1.0, 30.0);
    }
    if (const auto* v = o.find("place_timeout_s"); v && v->is_number()) {
        cfg.place_timeout_s = std::clamp(v->as_double(8.0), 2.0, 30.0);
    }
    if (const auto* v = o.find("allow_already_placed"); v && v->is_bool()) {
        cfg.allow_already_placed = v->as_bool();
    }
    if (const auto* v = o.find("max_reposition_attempts"); v && v->is_number()) {
        cfg.max_reposition_attempts = std::clamp(v->as_int(4), 1, 12);
    }
    return cfg;
}

bool is_forbidden_drop_text(std::string_view text) {
    const std::string norm = strip_ws_lower_zh(text);
    if (norm.empty()) return false;
    return common::contains_any(norm, {
        "丢在地上", "丢弃", "销毁", "扔掉", "丢掉",
        "drop", "discard", "destroy", "throwaway",
    });
}

bool is_place_action_text(std::string_view text) {
    if (is_forbidden_drop_text(text)) return false;
    const std::string norm = strip_ws_lower_zh(text);
    if (norm.empty()) return false;
    return common::contains_any(norm, {"放置", "摆放", "place"});
}

bool is_stow_action_text(std::string_view text) {
    if (is_forbidden_drop_text(text)) return false;
    const std::string norm = strip_ws_lower_zh(text);
    if (norm.empty()) return false;
    return common::contains_any(norm, {"收起", "收回", "收纳", "stow", "pickup", "packup"});
}

bool matches_appliance_name(std::string_view title, ApplianceKind target) {
    const std::string norm = strip_ws_lower_zh(title);
    if (norm.empty()) return false;

    const bool is_station = common::contains_any(norm, {"烹饪台", "料理台", "灶台", "便携灶", "cookingstation", "stove"});
    const bool is_pot = common::contains_any(norm, {"锅", "pot", "cauldron"});
    const bool is_oven = common::contains_any(norm, {"烤箱", "烤炉", "oven"});
    const bool is_juicer = common::contains_any(norm, {"榨汁机", "juicer", "blender"});

    switch (target) {
    case ApplianceKind::CookingStation: return is_station;
    case ApplianceKind::Pot: return is_pot;
    case ApplianceKind::Oven: return is_oven;
    case ApplianceKind::Juicer: return is_juicer;
    case ApplianceKind::Any: return is_station || is_pot || is_oven || is_juicer;
    }
    return false;
}

bool is_safe_place_click_y720(int y720) {
    return y720 >= portable_appliance_rois::kPlaceMinSafeY720 &&
           y720 <= portable_appliance_rois::kPlaceMaxSafeY720;
}

FootprintEval classify_preview_footprint(const ImageView& frame_bgr, const CoordMapper& mapper) {
    FootprintEval out{};
    if (frame_bgr.empty() || frame_bgr.channels() < 3) return out;
    const Rect& pf720 = portable_appliance_rois::kPreviewFootprintRoi720;
    const Rect roi = detail::map_720(mapper, pf720.x, pf720.y, pf720.w, pf720.h)
                         .clamped(frame_bgr.width(), frame_bgr.height());
    if (roi.empty()) return out;

    int total = 0;
    int green_cnt = 0;
    int red_cnt = 0;
    const int step = std::max(1, std::min(roi.w, roi.h) / 60);
    for (int y = roi.y; y < roi.y + roi.h; y += step) {
        for (int x = roi.x; x < roi.x + roi.w; x += step) {
            const std::uint8_t* p = frame_bgr.ptr(x, y);
            std::uint8_t h = 0, s = 0, v = 0;
            bgr_to_hsv_pixel(p[0], p[1], p[2], h, s, v);
            ++total;
            if (s >= 80 && v >= 70) {
                // 绿色可放置光圈：H in [35, 90]
                if (h >= 35 && h <= 90) {
                    ++green_cnt;
                } else if (h <= 12 || h >= 165) {
                    // 红色不可放置光圈：H in [0, 12] U [165, 179]
                    ++red_cnt;
                }
            }
        }
    }
    if (total <= 0) return out;
    out.green_ratio = static_cast<double>(green_cnt) / static_cast<double>(total);
    out.red_ratio = static_cast<double>(red_cnt) / static_cast<double>(total);
    if (out.green_ratio >= portable_appliance_rois::kFootprintMinRatio &&
        out.green_ratio >= out.red_ratio * 1.2) {
        out.state = FootprintState::GreenValid;
    } else if (out.red_ratio >= portable_appliance_rois::kFootprintMinRatio) {
        out.state = FootprintState::RedBlocked;
    } else {
        out.state = FootprintState::Unknown;
    }
    return out;
}

bool is_backpack_slot_occupied(const ImageView& frame_bgr,
                               const CoordMapper& mapper,
                               int col,
                               int row) {
    if (frame_bgr.empty() || frame_bgr.channels() < 3) return false;
    if (col < 0 || col >= static_cast<int>(portable_appliance_rois::kBackpackGridXs720.size()) ||
        row < 0 || row >= static_cast<int>(portable_appliance_rois::kBackpackGridYs720.size())) {
        return false;
    }
    const int cx720 = portable_appliance_rois::kBackpackGridXs720[static_cast<std::size_t>(col)];
    const int cy720 = portable_appliance_rois::kBackpackGridYs720[static_cast<std::size_t>(row)];
    const Rect cell = detail::map_720(mapper, cx720 - 20, cy720 - 20, 40, 40)
                          .clamped(frame_bgr.width(), frame_bgr.height());
    if (cell.empty()) return false;

    double sum_luma = 0.0;
    double sum_sq = 0.0;
    int sat_cnt = 0;
    int n = 0;
    for (int y = cell.y; y < cell.y + cell.h; y += 2) {
        for (int x = cell.x; x < cell.x + cell.w; x += 2) {
            const std::uint8_t* p = frame_bgr.ptr(x, y);
            const double luma = common::luma_rec601(p[0], p[1], p[2]);
            sum_luma += luma;
            sum_sq += luma * luma;
            std::uint8_t h = 0, s = 0, v = 0;
            bgr_to_hsv_pixel(p[0], p[1], p[2], h, s, v);
            if (s >= 45 && v >= 50) ++sat_cnt;
            ++n;
        }
    }
    if (n <= 0) return false;
    const double mean = sum_luma / static_cast<double>(n);
    const double var = std::max(0.0, sum_sq / static_cast<double>(n) - mean * mean);
    const double stddev = std::sqrt(var);
    const double sat_ratio = static_cast<double>(sat_cnt) / static_cast<double>(n);
    return stddev >= 18.0 || sat_ratio >= 0.12;
}

Rect portable_appliance_slot_crop_rect(const CoordMapper& mapper,
                                       int col,
                                       int row,
                                       int frame_w,
                                       int frame_h) noexcept {
    if (col < 0 || col >= static_cast<int>(portable_appliance_rois::kBackpackGridXs720.size()) ||
        row < 0 || row >= static_cast<int>(portable_appliance_rois::kBackpackGridYs720.size())) {
        return {};
    }
    const int cx720 = portable_appliance_rois::kBackpackGridXs720[static_cast<std::size_t>(col)];
    const int cy720 = portable_appliance_rois::kBackpackGridYs720[static_cast<std::size_t>(row)];
    return detail::map_720(mapper, cx720 - 33, cy720 - 33, 66, 66).clamped(frame_w, frame_h);
}

PortableApplianceResult deploy_portable_appliance(TaskContext& ctx,
                                                  const PortableApplianceConfig& cfg,
                                                  const BackpackItemRecognizer* recognizer_override) {
    PETIT_OP_SPAN(common::OpCategory::Action, "deploy_appliance");
    PortableApplianceResult res{};
    if (!ctx.frames || !ctx.touch || !ctx.clock || !ctx.mapper) {
        res.reason = "invalid_context";
        res.message = "便携厨具部署失败：TaskContext 未初始化。";
        return res;
    }

    NetworkReconnectGuard net_guard;
    auto cap0 = ctx.frames->capture();
    if (!cap0.ok() || cap0.value.empty()) {
        res.reason = "capture_failed";
        res.message = "便携厨具部署失败：无法获取画面。";
        return res;
    }

    const bool backpack_open_init = is_backpack_open_frame(ctx, cap0.value.view());

    // 1. 若当前未打开背包且身旁已有可交互烹饪台（允许复用），直接返回成功（不标记 placed_from_backpack）。
    //    背包已展开时详情提示可能含「煮/烤」等词，必须先排除背包态避免误判 already_present。
    if (cfg.allow_already_placed && !backpack_open_init && is_cook_interact_prompt(ctx, cap0.value.view())) {
        res.ok = true;
        res.already_present = true;
        res.placed_from_backpack = false;
        res.reason = "already_present";
        res.message = "当前身旁已有可用厨具，无需从背包放置。";
        return res;
    }

    // 2. 打开背包并切至家具页签（若已在家具页签则跳过冗余切换点击）。
    if (!backpack_open_init) {
        const Point bag_pt = detail::map_pt_720(*ctx.mapper,
                                                portable_appliance_rois::kBackpackOpenBtn720.x,
                                                portable_appliance_rois::kBackpackOpenBtn720.y);
        (void)ctx.touch->click(bag_pt.x, bag_pt.y);
        ctx.clock->sleep_s(0.6);
    }

    const double open_deadline = ctx.clock->now_s() + cfg.ui_timeout_s;
    bool bag_ready = false;
    bool already_on_furniture = false;
    while (!ctx.should_stop() && ctx.clock->now_s() < open_deadline) {
        auto cap = ctx.frames->capture();
        if (!cap.ok() || cap.value.empty()) break;
        if (net_guard.check_and_recover(ctx, cap.value.view()).recovered()) continue;
        if (is_backpack_open_frame(ctx, cap.value.view())) {
            bag_ready = true;
            already_on_furniture = is_furniture_tab_header(ctx, cap.value.view());
            break;
        }
        ctx.clock->sleep_s(0.25);
    }
    if (!bag_ready) {
        res.reason = ctx.should_stop() ? "stopped" : "backpack_open_timeout";
        res.message = "打开背包失败或超时，无法寻找便携厨具。";
        return res;
    }

    if (!already_on_furniture) {
        const Point furn_tab = detail::map_pt_720(*ctx.mapper,
                                                  portable_appliance_rois::kBackpackFurnitureTab720.x,
                                                  portable_appliance_rois::kBackpackFurnitureTab720.y);
        (void)ctx.touch->click(furn_tab.x, furn_tab.y);
        ctx.clock->sleep_s(0.45);
    }

    // 3. 扫描 4x8 家具网格，优先用共享 L1 背包识别器单批定位目标厨具，仍保留详情 OCR + y <= 502 + 禁点丢弃硬护栏。
    const BackpackItemRecognizer* bp = recognizer_override;
    if (bp == nullptr && ctx.coastal_ai != nullptr) {
        bp = ctx.coastal_ai->resolve_backpack_item_recognizer(ctx.resolver);
    }

    bool found_and_clicked_place = false;
    bool place_click_failed = false;
    auto try_probe_and_place_slot = [&](int col, int row) {
        const Point slot_pt = detail::map_pt_720(
            *ctx.mapper,
            portable_appliance_rois::kBackpackGridXs720[static_cast<std::size_t>(col)],
            portable_appliance_rois::kBackpackGridYs720[static_cast<std::size_t>(row)]);
        (void)ctx.touch->click(slot_pt.x, slot_pt.y);
        ctx.clock->sleep_s(0.30);

        auto cap_det = ctx.frames->capture();
        if (!cap_det.ok() || cap_det.value.empty()) return;
        const std::string title = ocr_roi_merged(ctx, cap_det.value.view(),
                                                 portable_appliance_rois::kDetailTitleRoi720);
        if (!matches_appliance_name(title, cfg.target)) {
            return;
        }

        // 二次硬校验：读取放置按钮 ROI，严禁命中「丢在地上/丢弃/Drop」，且仅在 y <= 502 安全区间点击。
        if (!ctx.ocr) return;
        const Rect& pb720 = portable_appliance_rois::kPlaceBtnRoi720;
        const Rect btn_roi = detail::map_720(*ctx.mapper, pb720.x, pb720.y, pb720.w, pb720.h);
        const auto btn_hits = ctx.ocr->recognize(cap_det.value.view(), btn_roi);
        for (const auto& h : btn_hits) {
            if (is_forbidden_drop_text(h.text)) {
                detail::emit_warn(ctx, "便携厨具详情页检测到禁止按钮（丢弃/丢在地上），已严格跳过。");
                continue;
            }
            if (!is_place_action_text(h.text)) continue;

            if (ctx.mapper->frame_height() <= 0) {
                detail::emit_warn(ctx, "便携厨具放置按钮校验失败：帧高度无效，拒绝点击。");
                continue;
            }
            const int cy_frame = h.box.y + h.box.h / 2;
            const int bottom_frame = h.box.y + h.box.h;
            const int min_safe_y_frame =
                detail::map_pt_720(*ctx.mapper, 640, portable_appliance_rois::kPlaceMinSafeY720).y;
            const int max_safe_y_frame =
                detail::map_pt_720(*ctx.mapper, 640, portable_appliance_rois::kPlaceMaxSafeY720).y;
            if (cy_frame < min_safe_y_frame || cy_frame > max_safe_y_frame ||
                bottom_frame > max_safe_y_frame) {
                detail::emit_warn(ctx, "便携厨具放置按钮纵坐标越过安全红线（cy=" +
                                           std::to_string(cy_frame) + ", bottom=" +
                                           std::to_string(bottom_frame) + ", max_safe=" +
                                           std::to_string(max_safe_y_frame) + "），拒绝点击。");
                continue;
            }

            const int cx_frame = h.box.x + h.box.w / 2;
            if (!ctx.touch->click(cx_frame, cy_frame)) {
                detail::emit_warn(ctx, "便携厨具详情页点击「放置」按钮失败，放弃本次放置点击。");
                place_click_failed = true;
                break;
            }
            res.appliance_name = title;
            found_and_clicked_place = true;
            ctx.clock->sleep_s(0.55);
            break;
        }
    };

    int page_reconnects = 0;
    constexpr int kMaxPageReconnects = 3;
    for (int page = 0; page < cfg.max_scroll_pages && !ctx.should_stop() && !found_and_clicked_place; ++page) {
        PETIT_OP_ROUND(ctx);
        auto cap_page = ctx.frames->capture();
        if (!cap_page.ok() || cap_page.value.empty()) break;
        if (net_guard.check_and_recover(ctx, cap_page.value.view()).recovered()) {
            if (page_reconnects < kMaxPageReconnects) {
                ++page_reconnects;
                --page;
                continue;
            }
        }

        std::vector<std::pair<int, int>> occupied_slots;
        occupied_slots.reserve(32);
        for (int row = 0; row < 8; ++row) {
            for (int col = 0; col < 4; ++col) {
                if (is_backpack_slot_occupied(cap_page.value.view(), *ctx.mapper, col, row)) {
                    occupied_slots.emplace_back(col, row);
                }
            }
        }

        bool used_model_scan = false;
        if (!occupied_slots.empty() && bp != nullptr && bp->ready() && !bp->circuit_open()) {
            std::vector<Rect> slot_rois;
            slot_rois.reserve(occupied_slots.size());
            for (const auto& [col, row] : occupied_slots) {
                slot_rois.push_back(portable_appliance_slot_crop_rect(
                    *ctx.mapper, col, row, cap_page.value.width(), cap_page.value.height()));
            }
            BackpackScanOptions scan_opts{};
            // 实机目录中日光小煮锅位于 Furniture，而烹饪台/煮锅/烤箱/榨汁机位于 Other，联合过滤避免漏匹配并屏蔽卡片。
            scan_opts.tabs = {"Furniture", "Other"};
            scan_opts.exclude_cards = true;
            scan_opts.skip_empty_check = true;
            if (const auto preds = bp->scan_slots(cap_page.value.view(), slot_rois, scan_opts);
                preds.has_value() && preds->size() == occupied_slots.size()) {
                used_model_scan = true;
                std::vector<std::pair<int, int>> matched_slots;
                std::vector<std::pair<int, int>> uncertain_slots;
                for (std::size_t i = 0; i < occupied_slots.size(); ++i) {
                    const auto& pred = (*preds)[i];
                    if (pred.is_empty()) continue;
                    if (pred.is_high_confidence()) {
                        const bool hit =
                            matches_appliance_name(pred.canonical_name, cfg.target) ||
                            matches_appliance_name(bp->bank().resolve_alias(pred.canonical_name), cfg.target);
                        if (hit) {
                            matched_slots.push_back(occupied_slots[i]);
                        }
                    } else {
                        uncertain_slots.push_back(occupied_slots[i]);
                    }
                }
                for (const auto& [col, row] : matched_slots) {
                    if (ctx.should_stop() || found_and_clicked_place || place_click_failed) break;
                    try_probe_and_place_slot(col, row);
                }
                for (const auto& [col, row] : uncertain_slots) {
                    if (ctx.should_stop() || found_and_clicked_place || place_click_failed) break;
                    try_probe_and_place_slot(col, row);
                }
            }
        }

        if (!used_model_scan) {
            for (const auto& [col, row] : occupied_slots) {
                if (ctx.should_stop() || found_and_clicked_place) break;
                try_probe_and_place_slot(col, row);
            }
        }

        if (!found_and_clicked_place && page + 1 < cfg.max_scroll_pages) {
            const Point p1 = detail::map_pt_720(*ctx.mapper, 1040, 560);
            const Point p2 = detail::map_pt_720(*ctx.mapper, 1040, 180);
            (void)ctx.touch->swipe(p1.x, p1.y, p2.x, p2.y, 350);
            ctx.clock->sleep_s(0.45);
        }
    }

    if (!found_and_clicked_place) {
        close_backpack_if_open(ctx);
        if (ctx.should_stop()) {
            res.reason = "stopped";
            res.message = "便携厨具部署已中止。";
        } else if (place_click_failed) {
            res.reason = "place_click_failed";
            res.message = "便携厨具详情页点击「放置」失败。";
        } else {
            res.reason = "appliance_not_found";
            res.message = "背包家具栏中未找到可用的便携厨具。";
        }
        return res;
    }

    // 4. 预览落点检测：仅在绿色可放置状态点击确认；遇红色阻挡则小步调整朝向/站位重试。
    const double place_deadline = ctx.clock->now_s() + cfg.place_timeout_s;
    bool placed = false;
    bool confirm_click_failed = false;
    for (int attempt = 0; attempt < cfg.max_reposition_attempts && !ctx.should_stop() &&
                          ctx.clock->now_s() < place_deadline;
         ++attempt) {
        auto cap_prev = ctx.frames->capture();
        if (!cap_prev.ok() || cap_prev.value.empty()) break;
        if (net_guard.check_and_recover(ctx, cap_prev.value.view()).recovered()) continue;

        const FootprintEval fp = classify_preview_footprint(cap_prev.value.view(), *ctx.mapper);
        if (fp.state == FootprintState::GreenValid) {
            const Point confirm_pt = detail::map_pt_720(*ctx.mapper,
                                                        portable_appliance_rois::kPlaceConfirmBtn720.x,
                                                        portable_appliance_rois::kPlaceConfirmBtn720.y);
            if (!ctx.touch->click(confirm_pt.x, confirm_pt.y)) {
                detail::emit_warn(ctx, "便携厨具绿色落点点击「确认」失败，准备重试。");
                confirm_click_failed = true;
                ctx.clock->sleep_s(0.35);
                continue;
            }
            ctx.clock->sleep_s(0.65);
            placed = true;
            break;
        }
        // 红框阻挡或尚未稳定：轻微滑动镜头转向空地后再测。
        const Point drag_a = detail::map_pt_720(*ctx.mapper, 640, 360);
        const Point drag_b = detail::map_pt_720(*ctx.mapper, 760, 360);
        (void)ctx.touch->swipe(drag_a.x, drag_a.y, drag_b.x, drag_b.y, 260);
        ctx.clock->sleep_s(0.45);
    }

    if (!placed) {
        if (!ctx.should_stop()) {
            const Point cancel_pt = detail::map_pt_720(*ctx.mapper,
                                                       portable_appliance_rois::kBackpackCloseBtn720.x,
                                                       portable_appliance_rois::kBackpackCloseBtn720.y);
            (void)ctx.touch->click(cancel_pt.x, cancel_pt.y);
            ctx.clock->sleep_s(0.35);
        }
        if (ctx.should_stop()) {
            res.reason = "stopped";
            res.message = "便携厨具部署已中止。";
        } else if (confirm_click_failed) {
            res.reason = "place_confirm_click_failed";
            res.message = "便携厨具绿色落点点击「确认」失败，已取消放置。";
        } else {
            res.reason = "footprint_blocked";
            res.message = "便携厨具落点受阻（未检测到绿色可放置区域），已取消放置。";
        }
        return res;
    }

    res.ok = true;
    res.placed_from_backpack = true;
    res.reason = "placed";
    res.message = "便携厨具已从背包成功放置。";
    return res;
}

PortableApplianceResult stow_portable_appliance(TaskContext& ctx,
                                                const PortableApplianceConfig& cfg) {
    PETIT_OP_SPAN(common::OpCategory::Action, "stow_appliance");
    PortableApplianceResult res{};
    if (!ctx.frames || !ctx.touch || !ctx.clock || !ctx.mapper) {
        res.reason = "invalid_context";
        res.message = "便携厨具回收失败：TaskContext 未初始化。";
        return res;
    }
    if (!ctx.ocr) {
        res.reason = "ocr_unavailable";
        res.message = "便携厨具回收失败：OCR 不可用。";
        return res;
    }

    NetworkReconnectGuard net_guard;
    const double deadline = ctx.clock->now_s() + cfg.ui_timeout_s;
    bool stow_click_failed = false;
    while ((cfg.ignore_stop || !ctx.should_stop()) && ctx.clock->now_s() < deadline) {
        auto cap = ctx.frames->capture();
        if (!cap.ok() || cap.value.empty()) break;
        if (net_guard.check_and_recover(ctx, cap.value.view()).recovered()) continue;

        const Rect& sr720 = portable_appliance_rois::kStowBtnRoi720;
        const Rect stow_roi = detail::map_720(*ctx.mapper, sr720.x, sr720.y, sr720.w, sr720.h);
        const auto hits = ctx.ocr->recognize(cap.value.view(), stow_roi);
        for (const auto& h : hits) {
            if (is_forbidden_drop_text(h.text)) continue;
            if (is_stow_action_text(h.text)) {
                const int cx = h.box.x + h.box.w / 2;
                const int cy = h.box.y + h.box.h / 2;
                if (!ctx.touch->click(cx, cy)) {
                    detail::emit_warn(ctx, "便携厨具点击「收起」按钮失败，稍后重试。");
                    stow_click_failed = true;
                    continue;
                }
                ctx.clock->sleep_s(0.55);
                res.ok = true;
                res.reason = "stowed";
                res.message = "便携厨具已安全收起至背包。";
                return res;
            }
        }
        ctx.clock->sleep_s(0.30);
    }

    if (!cfg.ignore_stop && ctx.should_stop()) {
        res.reason = "stopped";
        res.message = "便携厨具回收已中止。";
    } else if (stow_click_failed) {
        res.reason = "stow_click_failed";
        res.message = "便携厨具点击「收起」按钮失败，请手动确认回收。";
    } else {
        res.reason = "stow_button_not_found";
        res.message = "未检测到便携厨具收起按钮，请手动确认回收。";
    }
    return res;
}

}  // namespace petit
