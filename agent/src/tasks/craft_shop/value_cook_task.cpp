#include "petit/value_cook.hpp"

#include <algorithm>
#include <array>
#include <cmath>
#include <cstdint>
#include <fstream>
#include <map>
#include <optional>
#include <set>
#include <sstream>
#include <string>
#include <string_view>
#include <unordered_map>
#include <utility>
#include <vector>

#include "petit/backpack_scan.hpp"
#include "petit/coastal_ai.hpp"
#include "petit/common/text/ascii_str.hpp"
#include "petit/cooking_task.hpp"
#include "petit/image.hpp"
#include "petit/json_lite.hpp"
#include "petit/perception/onnx/backpack_item_recognizer.hpp"
#include "petit/resource_resolver.hpp"
#include "petit/tasks.hpp"
#include "petit/zh_text.hpp"

namespace petit {

namespace {

constexpr std::size_t kMaxPlanLogLines = 20;
constexpr int kPerfectProficiencyTier = 4;
constexpr int kMaxSlotPickerPages = 10;
constexpr int kMaxConsecutiveComboMisses = 3;
constexpr int kMaxMinusBadgeClears = 5;

// 720p 灶台食材选择列表几何标定（对齐上游 ingredient_grid.py SLOT_LIST 与 picker.py）。
constexpr RoiSpec kSlotPickerTitleRoi720{Anchor::TopLeft, 100.0, 26.0, 260.0, 40.0};
constexpr PointSpec kSlotPickerBackPt720{Anchor::TopRight, -58.0, 40.0};
constexpr RoiSpec kSlotPickerDetailNameRoi720{Anchor::TopLeft, 422.0, 193.0, 233.0, 38.0};
constexpr RoiSpec kSlotPickerListAreaRoi720{Anchor::TopLeft, 79.0, 136.0, 298.0, 520.0};
constexpr RoiSpec kSlotPickerPopupRoi720{Anchor::TopLeft, 520.0, 90.0, 240.0, 610.0};
constexpr std::array<double, 4> kSlotPickerCols720 = {136.0, 204.0, 272.0, 340.0};
constexpr double kSlotPickerFirstRowY720 = 171.0;
constexpr double kSlotPickerRowPitch720 = 69.56;
constexpr int kSlotPickerVisibleRows = 7;
constexpr double kSlotPickerGreyedStdMax = 25.0;
constexpr double kSlotPickerBadgeDx720 = 13.0;
constexpr double kSlotPickerBadgeDy720 = -24.0;
constexpr double kSlotPickerScrollX720 = 238.0;
constexpr double kSlotPickerScrollFromY720 = 540.0;
constexpr double kSlotPickerScrollToY720 = 220.0;
constexpr double kSlotPickerEndDiffMax = 1.5;

std::string trim_ascii(std::string_view raw) {
    std::size_t start = 0;
    while (start < raw.size() &&
           (raw[start] == ' ' || raw[start] == '\t' || raw[start] == '\r' || raw[start] == '\n')) {
        ++start;
    }
    std::size_t end = raw.size();
    while (end > start &&
           (raw[end - 1] == ' ' || raw[end - 1] == '\t' || raw[end - 1] == '\r' || raw[end - 1] == '\n')) {
        --end;
    }
    return std::string(raw.substr(start, end - start));
}

std::string to_lower_ascii(std::string_view raw) {
    std::string out(raw);
    for (char& ch : out) {
        if (ch >= 'A' && ch <= 'Z') {
            ch = static_cast<char>(ch - 'A' + 'a');
        }
    }
    return out;
}

std::optional<int> parse_non_negative_int(const JsonValue& val) {
    if (val.is_bool()) {
        return std::nullopt;
    }
    if (val.is_number()) {
        const double d = val.as_double(-1.0);
        if (!std::isfinite(d) || d < 0.0 || d > 999999.0 || std::floor(d) != d) {
            return std::nullopt;
        }
        return static_cast<int>(d);
    }
    if (val.is_string()) {
        const std::string t = trim_ascii(val.as_string());
        if (t.empty() || t.size() > 6) {
            return std::nullopt;
        }
        std::int64_t acc = 0;
        for (char ch : t) {
            if (ch < '0' || ch > '9') {
                return std::nullopt;
            }
            acc = acc * 10 + (ch - '0');
        }
        if (acc > 999999) {
            return std::nullopt;
        }
        return static_cast<int>(acc);
    }
    return std::nullopt;
}

std::optional<bool> parse_bool_option(const JsonValue& val) {
    if (val.is_bool()) {
        return val.as_bool();
    }
    if (val.is_string()) {
        const std::string norm = to_lower_ascii(trim_ascii(val.as_string()));
        if (norm == "true" || norm == "yes" || norm == "1") {
            return true;
        }
        if (norm == "false" || norm == "no" || norm == "0") {
            return false;
        }
    }
    return std::nullopt;
}

std::optional<CookMaxQuality> parse_strict_quality(std::string_view raw) {
    const std::string norm = to_lower_ascii(trim_ascii(raw));
    if (norm == "white" || norm == "normal") return CookMaxQuality::White;
    if (norm == "blue") return CookMaxQuality::Blue;
    if (norm == "purple") return CookMaxQuality::Purple;
    if (norm == "gold") return CookMaxQuality::Gold;
    return std::nullopt;
}

std::string strip_leading_plus(std::string s) {
    if (!s.empty() && s.front() == '+') {
        s.erase(s.begin());
    }
    return s;
}

std::string format_takings_summary(int portions,
                                   int total_cost,
                                   int total_sale,
                                   int total_rounding_tenths,
                                   bool bought) {
    const std::string value_label =
        bought ? "食材成本（肉、蛋、奶按买价，其余按回收价）" : "食材回收价";
    return std::to_string(portions) + " 份，" + value_label + "共 " + std::to_string(total_cost) +
           " 碎钱，成品共卖 " + std::to_string(total_sale) + " 碎钱，凑整多赚 " +
           strip_leading_plus(format_value_cook_signed_tenths(total_rounding_tenths));
}

void log_looser_threshold_hints(TaskContext& ctx,
                                const std::vector<std::vector<ValueUnit>>& slots,
                                const std::map<ValueUnit, int>& stock,
                                int least,
                                const std::set<std::string>& twice) {
    struct LooserOption {
        int threshold;
        const char* label;
    };
    const LooserOption options[2] = {
        {kValueCookLeastGood, "+0.2 及以上"},
        {kValueCookLeastEven, "不少卖就做"},
    };
    bool any_looser = false;
    std::string joined;
    int prev_count = 0;
    for (const auto& opt : options) {
        if (opt.threshold >= least) {
            continue;
        }
        any_looser = true;
        const auto plan = build_value_cook_schedule(slots, stock, opt.threshold, twice);
        int count = 0;
        for (const auto& combo : plan) {
            count += combo.portions;
        }
        if (count > prev_count) {
            if (!joined.empty()) {
                joined += "，";
            }
            joined += std::string("放宽到「") + opt.label + "」还能做 " + std::to_string(count) + " 份";
            prev_count = count;
        }
    }
    if (any_looser) {
        ctx.emit_log("「凑整要求」" + (joined.empty() ? std::string("放宽了也没有能做的搭配") : joined) + "。");
    }
}

std::string kind_display_name(std::string_view kind) {
    if (kind == "fruit") return "水果";
    if (kind == "vegetable") return "蔬菜";
    if (kind == "fish") return "鱼和海鲜";
    if (kind == "flower") return "花";
    return std::string(kind);
}

// ---- 移动端 720p 灶台选格列表视觉与触控原语 ----

std::string normalize_ingredient_name_for_match(std::string_view raw) {
    std::string norm = normalize_backpack_card_text(raw);
    if (norm.empty()) {
        norm = common::compact_ascii_ws(normalize_zh_ocr(raw));
    }
    return norm;
}

bool ingredient_names_match(std::string_view a,
                            std::string_view b,
                            const BackpackItemRecognizer* bp = nullptr) {
    if (a.empty() || b.empty()) return false;
    if (a == b) return true;
    const std::string na = normalize_ingredient_name_for_match(a);
    const std::string nb = normalize_ingredient_name_for_match(b);
    if (!na.empty() && na == nb) return true;
    if (bp != nullptr && bp->bank_ready()) {
        if (bp->bank().names_match(a, b)) return true;
        const std::string aa = bp->bank().resolve_alias(a);
        const std::string ab = bp->bank().resolve_alias(b);
        if (!aa.empty() && (aa == b || aa == ab)) return true;
        if (!ab.empty() && ab == a) return true;
    }
    return false;
}

// 提取指定中心点周围 64x64（720p 归一化）BGR24 切片，供 detect_creature_stars 与 read_bag_number 复用。
Image extract_picker_cell_64(const ImageView& frame_bgr, Point center, double scale) {
    const double s = std::max(0.25, scale);
    const int side = std::max(16, static_cast<int>(std::lround(static_cast<double>(kBagCellSize) * s)));
    const Rect r = Rect{center.x - side / 2, center.y - side / 2, side, side}
                       .clamped(frame_bgr.width(), frame_bgr.height());
    if (r.w < 16 || r.h < 16) return {};
    Image raw = to_bgr24(frame_bgr.subview(r));
    if (raw.empty()) return {};
    if (raw.width() == kBagCellSize && raw.height() == kBagCellSize) {
        return raw;
    }
    return resize(raw.view(), kBagCellSize, kBagCellSize, InterpMode::Bilinear);
}

// 判定选格列表该格是否灰显（不可放入当前槽位）：HSV V 标准差低于 25.0 视为灰显。
bool is_picker_cell_greyed(const ImageView& frame_bgr, Point center, double scale) noexcept {
    const double s = std::max(0.25, scale);
    const int x0 = std::clamp(center.x - static_cast<int>(std::lround(22.0 * s)), 0, frame_bgr.width());
    const int x1 = std::clamp(center.x + static_cast<int>(std::lround(22.0 * s)), 0, frame_bgr.width());
    const int y0 = std::clamp(center.y - static_cast<int>(std::lround(22.0 * s)), 0, frame_bgr.height());
    const int y1 = std::clamp(center.y + static_cast<int>(std::lround(18.0 * s)), 0, frame_bgr.height());
    if (x1 - x0 < 8 || y1 - y0 < 8) return true;

    double sum = 0.0;
    double sum_sq = 0.0;
    int cnt = 0;
    for (int y = y0; y < y1; ++y) {
        for (int x = x0; x < x1; ++x) {
            const std::uint8_t* p = frame_bgr.ptr(x, y);
            const double v = static_cast<double>(std::max({p[0], p[1], p[2]}));
            sum += v;
            sum_sq += v * v;
            ++cnt;
        }
    }
    if (cnt <= 0) return true;
    const double mean = sum / static_cast<double>(cnt);
    const double var = std::max(0.0, (sum_sq / static_cast<double>(cnt)) - mean * mean);
    return std::sqrt(var) < kSlotPickerGreyedStdMax;
}

// 检测选格列表格位右上角橙色「-」去料角标（相对中心 +13, -24）。
bool detect_picker_minus_badge(const ImageView& frame_bgr,
                               Point cell_center,
                               double scale,
                               Point& badge_pt_out) noexcept {
    const double s = std::max(0.25, scale);
    const int bx = cell_center.x + static_cast<int>(std::lround(kSlotPickerBadgeDx720 * s));
    const int by = cell_center.y + static_cast<int>(std::lround(kSlotPickerBadgeDy720 * s));
    const int rad = std::max(6, static_cast<int>(std::lround(10.0 * s)));
    const int x0 = std::clamp(bx - rad, 0, frame_bgr.width());
    const int x1 = std::clamp(bx + rad + 1, 0, frame_bgr.width());
    const int y0 = std::clamp(by - rad, 0, frame_bgr.height());
    const int y1 = std::clamp(by + rad + 1, 0, frame_bgr.height());
    if (x1 - x0 < 4 || y1 - y0 < 4) return false;

    int orange_px = 0;
    double sum_x = 0.0;
    double sum_y = 0.0;
    for (int y = y0; y < y1; ++y) {
        for (int x = x0; x < x1; ++x) {
            const std::uint8_t* p = frame_bgr.ptr(x, y);
            std::uint8_t h = 0, sat = 0, v = 0;
            bgr_to_hsv_pixel(p[0], p[1], p[2], h, sat, v);
            if (h >= 5 && h <= 25 && sat >= 140 && v >= 160) {
                ++orange_px;
                sum_x += static_cast<double>(x);
                sum_y += static_cast<double>(y);
            }
        }
    }
    const int min_px = std::max(10, static_cast<int>(std::lround(18.0 * s * s)));
    if (orange_px < min_px) return false;
    badge_pt_out = {
        static_cast<int>(std::lround(sum_x / static_cast<double>(orange_px))),
        static_cast<int>(std::lround(sum_y / static_cast<double>(orange_px))),
    };
    return true;
}

double list_area_mean_diff(const ImageView& a, const ImageView& b, const CoordMapper& mapper) noexcept {
    if (a.empty() || b.empty() || a.width() != b.width() || a.height() != b.height() ||
        a.channels() < 3 || b.channels() < 3) {
        return 255.0;
    }
    const Rect r = mapper.map_roi(kSlotPickerListAreaRoi720).clamped(a.width(), a.height());
    if (r.empty()) return 255.0;
    double acc = 0.0;
    int cnt = 0;
    for (int y = r.y; y < r.bottom(); y += 4) {
        for (int x = r.x; x < r.right(); x += 4) {
            const std::uint8_t* pa = a.ptr(x, y);
            const std::uint8_t* pb = b.ptr(x, y);
            acc += static_cast<double>(std::abs(static_cast<int>(pa[0]) - static_cast<int>(pb[0])) +
                                       std::abs(static_cast<int>(pa[1]) - static_cast<int>(pb[1])) +
                                       std::abs(static_cast<int>(pa[2]) - static_cast<int>(pb[2]))) /
                   3.0;
            ++cnt;
        }
    }
    return cnt > 0 ? (acc / static_cast<double>(cnt)) : 255.0;
}

std::string read_picker_detail_card_name(TaskContext& ctx,
                                         const ImageView& frame_bgr,
                                         const CoordMapper& mapper) {
    if (ctx.ocr == nullptr || frame_bgr.empty()) return {};
    const Rect roi = mapper.map_roi(kSlotPickerDetailNameRoi720).clamped(frame_bgr.width(), frame_bgr.height());
    if (roi.empty()) return {};
    std::string joined;
    for (const auto& h : ctx.ocr->recognize(frame_bgr, roi)) {
        if (h.score >= 0.30 && !h.text.empty()) {
            joined += h.text;
        }
    }
    return normalize_ingredient_name_for_match(joined);
}

// 在选格弹窗「− n +」区域查找右侧「+」圆钮（黄色气泡存在时按相对位置或圆形对比定位）。
std::optional<Point> detect_picker_popup_plus(const ImageView& frame_bgr, const CoordMapper& mapper) {
    if (frame_bgr.empty() || frame_bgr.channels() < 3) return std::nullopt;
    const Rect area = mapper.map_roi(kSlotPickerPopupRoi720).clamped(frame_bgr.width(), frame_bgr.height());
    if (area.w < 32 || area.h < 24) return std::nullopt;
    const double s = std::max(0.25, mapper.scale());
    const ImageView band = frame_bgr.subview(area);
    const Image hsv = bgr_to_hsv(band);
    if (hsv.empty()) return std::nullopt;

    Image yellow_mask(area.w, area.h, PixelFormat::Gray8, 0);
    for (int y = 0; y < area.h; ++y) {
        const std::uint8_t* hrow = hsv.row(y);
        std::uint8_t* mrow = yellow_mask.row(y);
        for (int x = 0; x < area.w; ++x) {
            const std::uint8_t h = hrow[x * 3 + 0];
            const std::uint8_t sat = hrow[x * 3 + 1];
            const std::uint8_t val = hrow[x * 3 + 2];
            mrow[x] = (h >= 15 && h <= 35 && sat >= 90 && val >= 170) ? 255u : 0u;
        }
    }
    const auto comps = connected_components(yellow_mask.view());
    const int min_area = std::max(40, static_cast<int>(std::lround(100.0 * s * s)));
    const int max_w = std::max(24, static_cast<int>(std::lround(90.0 * s)));
    const int max_h = std::max(18, static_cast<int>(std::lround(60.0 * s)));
    for (const auto& c : comps) {
        if (c.area < min_area || c.w > max_w || c.h > max_h) continue;
        // 气泡正下方约 32px 为滑块条，气泡右侧约 +110px 为「+」按钮（总跨度 221px）。
        const int px = std::clamp(
            area.x + c.x + c.w / 2 + static_cast<int>(std::lround(110.0 * s)), 0, frame_bgr.width() - 1);
        const int py = std::clamp(
            area.y + c.y + c.h + static_cast<int>(std::lround(26.0 * s)), 0, frame_bgr.height() - 1);
        return Point{px, py};
    }
    return std::nullopt;
}

bool close_slot_picker_to_stove(TaskContext& ctx,
                                const MobileCookingVision& vision,
                                Image* stove_frame_out = nullptr) {
    if (!ctx.touch || !ctx.frames || !ctx.clock || !ctx.mapper) return false;
    const Point back_pt = ctx.mapper->map_point(kSlotPickerBackPt720);
    for (int attempt = 0; attempt < 2 && !ctx.should_stop(); ++attempt) {
        if (!ctx.touch->click(back_pt.x, back_pt.y)) return false;
        ctx.clock->sleep_s(0.24);
        auto cap = ctx.frames->capture();
        if (!cap.ok() || cap.value.empty()) return false;
        if (vision.detect_cook_button(cap.value.view(), *ctx.mapper).has_value()) {
            if (stove_frame_out != nullptr) {
                *stove_frame_out = std::move(cap.value);
            }
            return true;
        }
    }
    return false;
}

struct SlotFillOutcome {
    bool ok = false;
    int usable_after_keep = 0;
    std::string stop_reason;
    std::string detail;
};

// 点击灶台槽位打开选格列表，清空冲突旧料，按严格安全护栏选入目标食材（及星级）并关闭返回灶台。
SlotFillOutcome fill_mobile_stove_slot(TaskContext& ctx,
                                       const MobileCookingVision& vision,
                                       Point slot_center,
                                       const ValueUnit& target,
                                       int desired_batch,
                                       const ValueCookConfig& cfg,
                                       const BackpackItemRecognizer* bp) {
    SlotFillOutcome out{};
    if (!ctx.frames || !ctx.touch || !ctx.clock || !ctx.mapper) {
        out.stop_reason = "stove_unavailable";
        return out;
    }
    if (target.stars > cfg.max_stars) {
        out.stop_reason = "star_limit_exceeded";
        out.detail = target.display_name() + " 超出星级上限 " + std::to_string(cfg.max_stars) + "★";
        return out;
    }

    // 1. 点击槽位打开选格列表（最多尝试 2 次）。
    Image picker_frame;
    bool opened = false;
    for (int attempt = 0; attempt < 2 && !ctx.should_stop(); ++attempt) {
        if (!ctx.touch->click(slot_center.x, slot_center.y)) {
            out.stop_reason = "touch_failed";
            return out;
        }
        ctx.clock->sleep_s(0.22);
        auto cap = ctx.frames->capture();
        if (!cap.ok() || cap.value.empty()) {
            out.stop_reason = "capture_failed";
            return out;
        }
        if (is_value_cook_slot_picker_open(ctx, cap.value.view(), *ctx.mapper)) {
            picker_frame = std::move(cap.value);
            opened = true;
            break;
        }
    }
    if (!opened) {
        out.stop_reason = ctx.should_stop() ? "manual_stop" : "slot_picker_open_failed";
        out.detail = "点击灶台槽位后未能打开食材选择列表";
        return out;
    }

    // 2. 分页检索并安全选料（最多翻 10 页，含旧选料橙色「-」清空、品质/星级/保留量守卫）。
    std::string guard_blocked_reason;
    const Point scroll_from = ctx.mapper->map_point({Anchor::TopLeft, kSlotPickerScrollX720, kSlotPickerScrollFromY720});
    const Point scroll_to = ctx.mapper->map_point({Anchor::TopLeft, kSlotPickerScrollX720, kSlotPickerScrollToY720});

    for (int page = 0; page < kMaxSlotPickerPages && !ctx.should_stop(); ++page) {
        auto cells = scan_value_cook_picker_page(ctx, picker_frame.view(), *ctx.mapper, bp);

        // 先清空当前页上已占用槽位但非目标食材/星级的橙色「-」角标，避免槽位混料。
        bool cleared_any = false;
        for (const auto& cell : cells) {
            if (!cell.has_minus_badge || ctx.should_stop()) continue;
            const bool same_item = !cell.name.empty() &&
                                   ingredient_names_match(cell.name, target.name, bp) &&
                                   cell.stars == target.stars;
            if (same_item) continue;
            for (int c = 0; c < kMaxMinusBadgeClears && !ctx.should_stop(); ++c) {
                (void)ctx.touch->click(cell.minus_pt.x, cell.minus_pt.y);
                ctx.clock->sleep_s(0.14);
                auto after = ctx.frames->capture();
                if (!after.ok() || after.value.empty()) break;
                picker_frame = std::move(after.value);
                Point dummy_pt{};
                if (!detect_picker_minus_badge(picker_frame.view(), cell.center, ctx.mapper->scale(), dummy_pt)) {
                    cleared_any = true;
                    break;
                }
            }
        }
        if (cleared_any) {
            cells = scan_value_cook_picker_page(ctx, picker_frame.view(), *ctx.mapper, bp);
        }

        for (auto& cell : cells) {
            if (ctx.should_stop()) break;
            if (cell.greyed) continue;

            // 先检查星级匹配：无星级目标只选 0★，有星级目标精确匹配星级。
            if (cell.stars != target.stars) continue;

            bool name_matched = !cell.name.empty() && ingredient_names_match(cell.name, target.name, bp);
            bool already_clicked_for_card = false;
            if (!name_matched && cell.name.empty() && ctx.ocr != nullptr) {
                // 未加载神经原型库时，先执行品质/星级/保留量预筛，安全通过后再点选读右侧详情卡名。
                std::string pre_reason;
                if (!value_cook_picker_cell_allowed(cell, cfg, 1, &pre_reason)) {
                    continue;
                }
                (void)ctx.touch->click(cell.center.x, cell.center.y);
                already_clicked_for_card = true;
                ctx.clock->sleep_s(0.16);
                auto card_cap = ctx.frames->capture();
                if (!card_cap.ok() || card_cap.value.empty()) {
                    out.stop_reason = "capture_failed";
                    (void)close_slot_picker_to_stove(ctx, vision);
                    return out;
                }
                picker_frame = std::move(card_cap.value);
                const std::string card_name = read_picker_detail_card_name(ctx, picker_frame.view(), *ctx.mapper);
                if (!card_name.empty()) {
                    cell.name = card_name;
                    name_matched = ingredient_names_match(card_name, target.name, bp);
                }
                if (!name_matched) {
                    // 误点进其他食材时立刻用去料角标撤回，保持槽位干净。
                    Point undo_pt{};
                    if (detect_picker_minus_badge(picker_frame.view(), cell.center, ctx.mapper->scale(), undo_pt)) {
                        (void)ctx.touch->click(undo_pt.x, undo_pt.y);
                        ctx.clock->sleep_s(0.14);
                        if (auto uc = ctx.frames->capture(); uc.ok() && !uc.value.empty()) {
                            picker_frame = std::move(uc.value);
                        }
                    }
                    continue;
                }
            }

            if (!name_matched) continue;

            // 严格执行品质上限、零炫彩、星级上限与保留件数守卫。
            std::string blocked;
            if (!value_cook_picker_cell_allowed(cell, cfg, 1, &blocked)) {
                guard_blocked_reason = blocked;
                continue;
            }

            const int usable_here = cell.count.has_value()
                                        ? std::max(0, *cell.count - cfg.keep)
                                        : (cfg.keep > 0 ? 0 : desired_batch);
            if (cfg.keep > 0 && usable_here <= 0) {
                guard_blocked_reason = "keep_reserve_guard";
                continue;
            }
            const int capped_batch = std::max(1, std::min(desired_batch, usable_here));

            // 选入该格位（若前面已为读取详情卡点击过则不重复点按）。
            if (!already_clicked_for_card) {
                if (!ctx.touch->click(cell.center.x, cell.center.y)) {
                    out.stop_reason = "touch_failed";
                    return out;
                }
                ctx.clock->sleep_s(0.18);
                auto after_pick = ctx.frames->capture();
                if (!after_pick.ok() || after_pick.value.empty()) {
                    out.stop_reason = "capture_failed";
                    return out;
                }
                picker_frame = std::move(after_pick.value);
            }

            // 若弹窗出现「− n +」快捷加量条且需 >1 份，则按需补点「+」至 capped_batch。
            if (capped_batch > 1) {
                if (const auto plus_pt = detect_picker_popup_plus(picker_frame.view(), *ctx.mapper);
                    plus_pt.has_value()) {
                    for (int k = 1; k < capped_batch && !ctx.should_stop(); ++k) {
                        (void)ctx.touch->click(plus_pt->x, plus_pt->y);
                        ctx.clock->sleep_s(0.12);
                    }
                }
            }

            if (!close_slot_picker_to_stove(ctx, vision)) {
                out.stop_reason = "slot_picker_close_failed";
                out.detail = "选完食材后未能返回灶台界面";
                return out;
            }
            out.ok = true;
            out.usable_after_keep = usable_here;
            return out;
        }

        // 当前页未找到目标，向下滑动一页；画面不再变化则判定到底。
        if (!ctx.touch->swipe(scroll_from.x, scroll_from.y, scroll_to.x, scroll_to.y, 320)) {
            out.stop_reason = "touch_failed";
            break;
        }
        ctx.clock->sleep_s(0.24);
        auto next_cap = ctx.frames->capture();
        if (!next_cap.ok() || next_cap.value.empty()) {
            out.stop_reason = "capture_failed";
            break;
        }
        if (list_area_mean_diff(picker_frame.view(), next_cap.value.view(), *ctx.mapper) <= kSlotPickerEndDiffMax) {
            break;
        }
        picker_frame = std::move(next_cap.value);
    }

    (void)close_slot_picker_to_stove(ctx, vision);
    if (out.stop_reason.empty()) {
        if (ctx.should_stop()) {
            out.stop_reason = "manual_stop";
        } else if (!guard_blocked_reason.empty()) {
            out.stop_reason = guard_blocked_reason;
            out.detail = "目标食材「" + target.display_name() + "」触发安全守卫（" + guard_blocked_reason + "）";
        } else {
            out.stop_reason = "ingredient_not_found";
            out.detail = "选格列表中未找到可用食材「" + target.display_name() + "」";
        }
    }
    return out;
}

// ---- 实时灶台食材价格目录加载（harvest_catalog.json + 常见基础食材回收/买价） ----

struct MaterialPriceEntry {
    int base_sell_price = 0; // 无星级或 1★ 回收价
    int buy_price = 0;       // 商店买价（仅肉/蛋/奶 > 0）
    bool starred = false;

    [[nodiscard]] int price_for_stars(int stars) const noexcept {
        if (base_sell_price <= 0) return 0;
        if (!starred || stars <= 1) return base_sell_price;
        if (stars == 2) return static_cast<int>(std::lround(static_cast<double>(base_sell_price) * 4.0 / 3.0));
        if (stars == 3) return static_cast<int>(std::lround(static_cast<double>(base_sell_price) * 5.0 / 3.0));
        return base_sell_price;
    }
};

std::unordered_map<std::string, MaterialPriceEntry> load_material_price_table(const ResourceResolver* resolver) {
    std::unordered_map<std::string, MaterialPriceEntry> table;
    // 商店基础食材（卖 2，买 10）。
    for (const char* shop_name : {"肉", "蛋", "奶"}) {
        table[shop_name] = MaterialPriceEntry{2, 10, false};
    }
    // 常见果树与竹笋基础回收价（与上游 catalog 保持一致）。
    for (const char* tree_name : {"李子", "芒果", "苹果", "牛油果", "仙人掌果", "竹笋"}) {
        table[tree_name] = MaterialPriceEntry{2, 0, false};
    }
    if (resolver == nullptr) return table;

    if (const auto hc_path = resolver->resolve_data("harvest_catalog.json"); hc_path.has_value()) {
        std::ifstream ifs(*hc_path, std::ios::binary);
        if (ifs) {
            std::ostringstream oss;
            oss << ifs.rdbuf();
            const auto parsed = parse_json(oss.str());
            if (parsed.ok() && parsed.value.is_object()) {
                if (const auto* species = parsed.value.find("species"); species && species->is_array()) {
                    for (const auto& sp : species->as_array()) {
                        if (!sp.is_object()) continue;
                        const auto* nm = sp.find("name");
                        const auto* pr = sp.find("price");
                        if (!nm || !nm->is_string() || !pr || !pr->is_number()) continue;
                        const int price = pr->as_int(0);
                        if (price <= 0) continue;
                        const std::string kind = (sp.find("kind") && sp.find("kind")->is_string())
                                                     ? sp.find("kind")->as_string()
                                                     : std::string();
                        const bool is_starred = (kind == "fish" || kind == "shore" || kind == "bug");
                        table[nm->as_string()] = MaterialPriceEntry{price, 0, is_starred};
                    }
                }
            }
        }
    }
    return table;
}

// 从当前实时灶台帧识别菜谱名与熟练度徽章（复用 1280×720 详情卡标定 ROI）。
// 返回值：4 表示已正向确认「完美」；0..3 表示明确识别为非完美（如待掌握/熟练/精通/进度分数）；
// std::nullopt 表示无 OCR 或徽章区未读出文本（如纯图标/合成帧）。
std::optional<int> detect_live_stove_proficiency_tier(TaskContext& ctx,
                                                      const ImageView& stove_frame,
                                                      std::string* dish_name_out,
                                                      std::string* badge_text_out) {
    if (ctx.ocr == nullptr || ctx.mapper == nullptr || stove_frame.empty()) {
        return std::nullopt;
    }

    const Rect title_roi =
        ctx.mapper->map_roi({Anchor::TopLeft, 520.0, 195.0, 260.0, 62.0})
            .clamped(stove_frame.width(), stove_frame.height());
    if (!title_roi.empty() && dish_name_out != nullptr) {
        std::string title_joined;
        for (const auto& h : ctx.ocr->recognize(stove_frame, title_roi)) {
            if (!h.text.empty()) title_joined += h.text;
        }
        const std::string norm_title = common::compact_ascii_ws(normalize_zh_ocr(title_joined));
        if (!norm_title.empty()) {
            *dish_name_out = norm_title;
        }
    }

    const Rect badge_roi =
        ctx.mapper->map_roi({Anchor::TopLeft, 530.0, 250.0, 240.0, 82.0})
            .clamped(stove_frame.width(), stove_frame.height());
    if (badge_roi.empty()) {
        return std::nullopt;
    }

    std::string raw_badge;
    for (const auto& h : ctx.ocr->recognize(stove_frame, badge_roi)) {
        if (!h.text.empty()) raw_badge += h.text;
    }
    const std::string badge = common::compact_ascii_ws(normalize_zh_ocr(raw_badge));
    if (badge_text_out != nullptr) {
        *badge_text_out = badge;
    }
    if (badge.empty()) {
        return std::nullopt;
    }

    const std::string badge_lower = to_lower_ascii(badge);
    if (badge.find("待掌握") != std::string::npos ||
        badge.find("未掌握") != std::string::npos ||
        badge.find("未解锁") != std::string::npos ||
        badge_lower.find("unmastered") != std::string::npos) {
        return 0;
    }
    if (badge.find("完美") != std::string::npos ||
        badge_lower.find("perfect") != std::string::npos) {
        return kPerfectProficiencyTier;
    }
    if (badge.find("精通") != std::string::npos ||
        badge.find("大师") != std::string::npos ||
        badge.find("优秀") != std::string::npos) {
        return 3;
    }
    if (badge.find("熟练") != std::string::npos ||
        badge.find("熟悉") != std::string::npos ||
        badge.find("良好") != std::string::npos) {
        return 2;
    }
    if (badge.find("初学") != std::string::npos ||
        badge.find("入门") != std::string::npos ||
        badge.find("生疏") != std::string::npos ||
        badge.find("学徒") != std::string::npos ||
        badge.find("普通") != std::string::npos ||
        badge.find('/') != std::string::npos) {
        return 1;
    }
    // 读出非空徽章文本但未命中「完美」时按未达完美处理，避免非完美菜谱误按 ×1.2 估算。
    return 1;
}

// 通过打开每个灶台槽位的选格列表读取真实可用库存（构建实时 ValueCookPantrySpec）。
struct LivePantrySurveyResult {
    bool ok = false;
    ValueCookPantrySpec pantry{};
    std::string stop_reason;
    std::string message;
};

LivePantrySurveyResult survey_live_stove_pantry(TaskContext& ctx,
                                                const ValueCookConfig& cfg,
                                                const MobileCookingVision& vision,
                                                const ImageView& stove_frame,
                                                const MobileSlotSafetyReport& initial_slots,
                                                const IngredientTierTable& tiers,
                                                const BackpackItemRecognizer* bp) {
    LivePantrySurveyResult res{};
    const auto prices = load_material_price_table(ctx.resolver);
    res.pantry.dish_name = "当前灶台菜谱";

    std::string badge_text;
    const auto detected_tier =
        detect_live_stove_proficiency_tier(ctx, stove_frame, &res.pantry.dish_name, &badge_text);
    if (detected_tier.has_value()) {
        res.pantry.proficiency_tier = *detected_tier;
        if (*detected_tier != kPerfectProficiencyTier) {
            res.ok = false;
            res.stop_reason = "not_perfect";
            res.message = "性价比做饭未完成：当前灶台菜谱「" + res.pantry.dish_name +
                          "」熟练度为「" + (badge_text.empty() ? std::string("非完美") : badge_text) +
                          "」，无法获取最佳收益，请先将熟练度提升至完美。";
            return res;
        }
        ctx.emit_log("性价比做饭：已核验当前灶台菜谱「" + res.pantry.dish_name + "」熟练度为完美。");
    } else {
        // 无 OCR 能力或熟练度徽章未检出可读文本时记录显式诊断告警，避免静默假设完美熟练度。
        res.pantry.proficiency_tier = kPerfectProficiencyTier;
        ctx.emit_log("性价比做饭提示：未能通过 OCR 核验当前灶台菜谱「" + res.pantry.dish_name +
                     "」的「完美」熟练度徽章，将按完美熟练度（×1.2）继续估算；请确认已手动选中完美菜谱。");
    }

    const Point scroll_from = ctx.mapper->map_point({Anchor::TopLeft, kSlotPickerScrollX720, kSlotPickerScrollFromY720});
    const Point scroll_to = ctx.mapper->map_point({Anchor::TopLeft, kSlotPickerScrollX720, kSlotPickerScrollToY720});

    for (std::size_t idx = 0; idx < initial_slots.slots.size() && !ctx.should_stop(); ++idx) {
        const Point slot_pt = initial_slots.slots[idx].center;
        Image picker_frame;
        bool opened = false;
        for (int attempt = 0; attempt < 2 && !ctx.should_stop(); ++attempt) {
            if (!ctx.touch->click(slot_pt.x, slot_pt.y)) {
                res.stop_reason = "touch_failed";
                res.message = "性价比做饭未完成：打开第 " + std::to_string(idx + 1) + " 格食材列表触控失败。";
                return res;
            }
            ctx.clock->sleep_s(0.22);
            auto cap = ctx.frames->capture();
            if (!cap.ok() || cap.value.empty()) {
                res.stop_reason = "capture_failed";
                res.message = "性价比做饭未完成：扫描第 " + std::to_string(idx + 1) + " 格食材列表时截屏失败。";
                return res;
            }
            if (is_value_cook_slot_picker_open(ctx, cap.value.view(), *ctx.mapper)) {
                picker_frame = std::move(cap.value);
                opened = true;
                break;
            }
        }
        if (!opened) {
            res.stop_reason = ctx.should_stop() ? "manual_stop" : "slot_picker_open_failed";
            res.message = "性价比做饭未完成：点击第 " + std::to_string(idx + 1) +
                          " 格槽位后未能打开选格列表，已停止以防盲目开火。";
            return res;
        }

        std::vector<ValueUnit> slot_units;
        std::vector<std::string> slot_names;
        std::set<std::string> seen_names;
        std::set<ValueUnit> seen_units;

        for (int page = 0; page < kMaxSlotPickerPages && !ctx.should_stop(); ++page) {
            const auto cells = scan_value_cook_picker_page(ctx, picker_frame.view(), *ctx.mapper, bp);
            for (const auto& cell : cells) {
                if (cell.greyed || cell.name.empty()) continue;
                if (seen_names.insert(cell.name).second) {
                    slot_names.push_back(cell.name);
                }
                if (!value_cook_picker_cell_allowed(cell, cfg, 1)) continue;
                const auto pit = prices.find(cell.name);
                if (pit == prices.end()) continue;
                const int unit_price = pit->second.price_for_stars(cell.stars);
                if (unit_price <= 0) continue;

                ValueUnit u{};
                u.price = unit_price;
                u.name = cell.name;
                u.stars = cell.stars;
                u.bought = pit->second.buy_price;
                if (const auto* info = tiers.find(cell.name); info != nullptr) {
                    u.tier = info->level;
                }
                if (seen_units.insert(u).second) {
                    slot_units.push_back(u);
                }
                if (cell.count.has_value() && *cell.count > 0) {
                    res.pantry.stock[u] = std::max(res.pantry.stock[u], *cell.count);
                }
            }

            if (!ctx.touch->swipe(scroll_from.x, scroll_from.y, scroll_to.x, scroll_to.y, 320)) {
                break;
            }
            ctx.clock->sleep_s(0.24);
            auto next_cap = ctx.frames->capture();
            if (!next_cap.ok() || next_cap.value.empty()) break;
            if (list_area_mean_diff(picker_frame.view(), next_cap.value.view(), *ctx.mapper) <= kSlotPickerEndDiffMax) {
                break;
            }
            picker_frame = std::move(next_cap.value);
        }

        if (!close_slot_picker_to_stove(ctx, vision)) {
            res.stop_reason = "slot_picker_close_failed";
            res.message = "性价比做饭未完成：扫描完第 " + std::to_string(idx + 1) + " 格后未能返回灶台界面。";
            return res;
        }
        if (slot_units.empty()) {
            res.stop_reason = "slot_inventory_unreadable";
            res.message = "性价比做饭未完成：第 " + std::to_string(idx + 1) +
                          " 格未能读出带价格资料且符合安全守卫的可用食材，已安全停止。";
            return res;
        }
        res.pantry.slot_accepts.push_back(std::move(slot_names));
        res.pantry.units_by_slot.push_back(std::move(slot_units));
    }

    if (ctx.should_stop()) {
        res.stop_reason = "manual_stop";
        res.message = "性价比做饭已停止。";
        return res;
    }
    res.ok = !res.pantry.units_by_slot.empty();
    if (!res.ok) {
        res.stop_reason = "slot_inventory_unreadable";
        res.message = "性价比做饭未完成：未能读取灶台槽位库存。";
    }
    return res;
}

// 判定某槽位在完成一批次烹饪后是否允许信任游戏自动续料保持在位（PR #1879 无星级续料保护）：
// 仅当该槽位食材无星级（value_cook_stays_in_several(false) == true）、
// 库存仍有剩余、且除当前同种食材所占槽位外无其他槽位接受该食材（value_cook_alone_for_refill == true）时允许留位。
bool can_trust_auto_refill_after_batch(const ValueCombo& combo,
                                       std::size_t slot_idx,
                                       const std::vector<std::vector<std::string>>& slot_accepts,
                                       const std::map<ValueUnit, int>& remaining_stock) {
    const ValueUnit& u = combo.units[slot_idx];
    if (!value_cook_stays_in_several(u.starred())) {
        return false;
    }
    const auto sit = remaining_stock.find(u);
    if (sit == remaining_stock.end() || sit->second <= 0) {
        return false;
    }
    std::vector<int> shared_indices;
    for (std::size_t i = 0; i < combo.units.size(); ++i) {
        if (combo.units[i].name == u.name) {
            shared_indices.push_back(static_cast<int>(i));
        }
    }
    return value_cook_alone_for_refill(shared_indices, u.name, slot_accepts);
}

ValueCookTaskResult execute_value_cook_on_stove(
    TaskContext& ctx,
    const ValueCookConfig& cfg,
    const MobileCookingVision& vision,
    const std::vector<std::vector<ValueUnit>>& filtered_slots,
    const std::vector<std::vector<std::string>>& raw_accepts,
    std::map<ValueUnit, int> usable_stock,
    int least,
    const std::set<std::string>& twice,
    ValueCookTaskResult res) {
    const BackpackItemRecognizer* bp =
        (ctx.coastal_ai != nullptr) ? ctx.coastal_ai->resolve_backpack_item_recognizer(ctx.resolver) : nullptr;

    auto init_cap = ctx.frames->capture();
    if (!init_cap.ok() || init_cap.value.empty()) {
        res.ok = false;
        res.stop_reason = "capture_failed";
        res.message = "性价比做饭未完成：灶台画面截帧失败。";
        ctx.emit_log(res.message);
        return res;
    }
    const auto init_btn = vision.detect_cook_button(init_cap.value.view(), *ctx.mapper);
    if (!init_btn.has_value()) {
        res.ok = false;
        res.stop_reason = "stove_not_found";
        res.message = "性价比做饭未完成：未检测到灶台烹饪界面。";
        ctx.emit_log(res.message);
        return res;
    }
    const auto init_slots =
        MobileCookingVision::inspect_slots(init_cap.value.view(), *ctx.mapper, cfg.max_quality, init_btn, bp);
    if (!init_slots.allowed) {
        res.ok = false;
        res.stop_reason = init_slots.blocked_reason;
        res.message = "性价比做饭未完成：灶台右侧槽位校验未通过（" + init_slots.blocked_reason + "）。";
        ctx.emit_log(res.message);
        return res;
    }
    if (init_slots.slots.size() != filtered_slots.size()) {
        res.ok = false;
        res.stop_reason = "slot_count_mismatch";
        res.message = "性价比做饭未完成：灶台槽位数（" + std::to_string(init_slots.slots.size()) +
                      "）与规划槽位数（" + std::to_string(filtered_slots.size()) + "）不一致。";
        ctx.emit_log(res.message);
        return res;
    }

    std::vector<Point> slot_centers;
    slot_centers.reserve(init_slots.slots.size());
    for (const auto& sl : init_slots.slots) {
        slot_centers.push_back(sl.center);
    }

    std::vector<std::optional<ValueUnit>> seated(filtered_slots.size(), std::nullopt);
    std::set<std::vector<ValueUnit>> skipped;
    int consecutive_misses = 0;
    std::string last_miss_reason;

    while (!ctx.should_stop()) {
        if (cfg.max_portions > 0 && res.portions_completed >= cfg.max_portions) {
            res.ok = true;
            res.stop_reason = "portions_reached";
            break;
        }
        if (consecutive_misses >= kMaxConsecutiveComboMisses) {
            res.ok = false;
            res.stop_reason = last_miss_reason.empty() ? "ingredient_choice_failed" : last_miss_reason;
            break;
        }

        std::vector<ValueUnit> current_seated;
        bool all_seated = true;
        for (const auto& s : seated) {
            if (!s.has_value()) {
                all_seated = false;
                break;
            }
            current_seated.push_back(*s);
        }
        const auto combo = pick_best_value_combo(
            filtered_slots, usable_stock, least, twice,
            all_seated ? current_seated : std::vector<ValueUnit>{}, skipped);
        if (!combo.has_value()) {
            res.ok = (res.portions_completed > 0) || (consecutive_misses == 0);
            res.stop_reason = (res.portions_completed > 0)
                                  ? "no_pair"
                                  : (last_miss_reason.empty() ? "no_pair" : last_miss_reason);
            break;
        }

        int combo_target = combo->portions;
        if (cfg.max_portions > 0) {
            combo_target = std::min(combo_target, cfg.max_portions - res.portions_completed);
        }
        if (combo_target <= 0) {
            res.ok = true;
            res.stop_reason = "portions_reached";
            break;
        }

        int combo_done = 0;
        bool combo_failed = false;
        while (combo_done < combo_target && !ctx.should_stop()) {
            const int batch = std::min(kValueCookBatch, combo_target - combo_done);

            // 1. 仅对未就位或需续料复核的槽位打开选格列表换料。
            bool slot_fill_ok = true;
            int effective_batch = batch;
            for (std::size_t si = 0; si < combo->units.size() && !ctx.should_stop(); ++si) {
                if (seated[si].has_value() && *seated[si] == combo->units[si]) {
                    continue;
                }
                const auto fill = fill_mobile_stove_slot(
                    ctx, vision, slot_centers[si], combo->units[si], effective_batch, cfg, bp);
                if (!fill.ok) {
                    slot_fill_ok = false;
                    last_miss_reason = fill.stop_reason;
                    ctx.emit_log("性价比做饭：第 " + std::to_string(si + 1) + " 格换料未通过（" +
                                 fill.stop_reason + (fill.detail.empty() ? "" : ("，" + fill.detail)) + "）。");
                    // 选格器打不开/触控/截屏/严重安全阻断立即失败闭合，绝不盲目重试或开火。
                    if (fill.stop_reason == "slot_picker_open_failed" ||
                        fill.stop_reason == "slot_picker_close_failed" ||
                        fill.stop_reason == "capture_failed" ||
                        fill.stop_reason == "touch_failed" ||
                        fill.stop_reason == "manual_stop" ||
                        fill.stop_reason == "radiant_slot" ||
                        fill.stop_reason == "gold_slot" ||
                        fill.stop_reason == "purple_slot" ||
                        fill.stop_reason == "blue_slot" ||
                        fill.stop_reason == "star_limit_exceeded" ||
                        fill.stop_reason == "keep_reserve_guard") {
                        res.ok = false;
                        res.stop_reason = fill.stop_reason;
                        res.message = "性价比做饭已停止：" +
                                      (fill.detail.empty() ? fill.stop_reason : fill.detail) + "。";
                        ctx.emit_log(res.message);
                        return res;
                    }
                    break;
                }
                seated[si] = combo->units[si];
                if (cfg.keep > 0 && fill.usable_after_keep > 0) {
                    effective_batch = std::min(effective_batch, fill.usable_after_keep);
                }
            }

            if (!slot_fill_ok) {
                combo_failed = true;
                break;
            }
            if (ctx.should_stop()) break;

            // 2. 开火前二次核验灶台槽位品质与开始按钮，防止换料后潜入超限品质/炫彩食材。
            auto pre_cap = ctx.frames->capture();
            if (!pre_cap.ok() || pre_cap.value.empty()) {
                res.ok = false;
                res.stop_reason = "capture_failed";
                res.message = "性价比做饭未完成：开火前截屏失败。";
                ctx.emit_log(res.message);
                return res;
            }
            const auto pre_btn = vision.detect_cook_button(pre_cap.value.view(), *ctx.mapper);
            if (!pre_btn.has_value() || !pre_btn->enabled) {
                combo_failed = true;
                last_miss_reason = pre_btn.has_value() ? "ingredients_exhausted" : "stove_not_found";
                break;
            }
            const auto pre_slots =
                MobileCookingVision::inspect_slots(pre_cap.value.view(), *ctx.mapper, cfg.max_quality, pre_btn, bp);
            if (!pre_slots.allowed) {
                res.ok = false;
                res.stop_reason = pre_slots.blocked_reason;
                res.message = "性价比做饭已安全停机：换料后槽位品质复核未通过（" +
                              pre_slots.blocked_reason + "）。";
                ctx.emit_log(res.message);
                return res;
            }

            // 3. 委托既有自动烹饪引擎执行本批次（最多 5 份），复用防炫彩弹窗、跳动画与完整结算。
            AutoCookTaskConfig step_cfg{};
            step_cfg.mode = CookMode::AutoCook;
            step_cfg.max_quality = cfg.max_quality;
            step_cfg.max_rounds = 1;
            step_cfg.auto_max_batch = (effective_batch >= kValueCookBatch);
            step_cfg.target_batch = effective_batch;
            step_cfg.skip_animation = true;
            step_cfg.auto_confirm = true;

            const AutoCookTaskResult cook_res = run_auto_cook_task(ctx, step_cfg, &vision);
            if (cook_res.rounds_completed > 0 || cook_res.dishes_completed > 0) {
                const int cooked = (cook_res.dishes_completed > 0)
                                       ? std::min(effective_batch, cook_res.dishes_completed)
                                       : effective_batch;
                res.rounds_completed += std::max(1, cook_res.rounds_completed);
                res.portions_completed += cooked;
                res.total_cost += combo->total_cost() * cooked;
                res.total_sale += combo->sale() * cooked;
                res.total_rounding_tenths += combo->rounding() * cooked;
                for (const auto& u : combo->units) {
                    if (u.bought > 0) res.used_bought_ingredient = true;
                    if (const auto it = usable_stock.find(u); it != usable_stock.end()) {
                        it->second = std::max(0, it->second - cooked);
                        if (it->second == 0) usable_stock.erase(it);
                    }
                }
                combo_done += cooked;
                consecutive_misses = 0;

                // 无星级续料保护：不满足安全留位条件的槽位立即清零 seated，下一轮强制重新选格校验。
                for (std::size_t si = 0; si < combo->units.size(); ++si) {
                    if (!can_trust_auto_refill_after_batch(*combo, si, raw_accepts, usable_stock)) {
                        seated[si].reset();
                    }
                }
            } else {
                // Fail-closed：仅本组合明确因食材不足（ingredients_exhausted）无法开火时跳过当前搭配尝试下一组合；
                // 其余任何安全阻断或环境异常（含 radiant_confirm_modal / hq_warning_modal / hq_confirm_no_response /
                // backpack_full / excluded_item_slot / excluded_item_model_unavailable / crab_slot / batch_unsafe /
                // 品质槽位阻断 / 手动停机 / 截屏失败 / 离开灶台界面等）一律立即硬停，绝不切下一组合。
                const bool recoverable_combo_miss = (cook_res.stop_reason == "ingredients_exhausted");
                if (!recoverable_combo_miss) {
                    res.ok = false;
                    res.stop_reason = cook_res.stop_reason.empty() ? "cook_round_failed" : cook_res.stop_reason;
                    res.message = cook_res.message.empty()
                                      ? ("性价比做饭已停止：" + res.stop_reason)
                                      : cook_res.message;
                    ctx.emit_log(res.message);
                    return res;
                }
                combo_failed = true;
                last_miss_reason = cook_res.stop_reason;
                break;
            }
        }

        if (combo_failed) {
            ++consecutive_misses;
            skipped.insert(combo->key());
            std::fill(seated.begin(), seated.end(), std::nullopt);
        }
    }

    if (ctx.should_stop()) {
        res.ok = false;
        res.stop_reason = "manual_stop";
        res.message = "性价比做饭已手动停止（已完成 " +
                      format_takings_summary(res.portions_completed, res.total_cost, res.total_sale,
                                             res.total_rounding_tenths, res.used_bought_ingredient) +
                      "）。";
    } else if (res.portions_completed > 0) {
        res.ok = true;
        res.message = "性价比做饭完成：共做 " +
                      format_takings_summary(res.portions_completed, res.total_cost, res.total_sale,
                                             res.total_rounding_tenths, res.used_bought_ingredient) +
                      "。";
    } else if (res.stop_reason == "no_pair") {
        log_looser_threshold_hints(ctx, filtered_slots, usable_stock, least, twice);
        res.ok = true;
        res.message = "性价比做饭结束：没有划算的搭配了。";
    } else {
        res.ok = false;
        res.message = "性价比做饭未完成：未能完成任何划算搭配（" + res.stop_reason + "）。";
    }
    ctx.emit_log(res.message);
    return res;
}

ValueCookTaskResult run_pantry_value_cook(TaskContext& ctx,
                                          const ValueCookConfig& cfg,
                                          const IngredientTierTable& tiers,
                                          const std::map<std::string, int>& kind_limits,
                                          int least,
                                          const MobileCookingVision* vision_override) {
    ValueCookTaskResult res{};
    const auto& pantry = *cfg.pantry;

    if (pantry.proficiency_tier != kPerfectProficiencyTier) {
        res.ok = false;
        res.stop_reason = "not_perfect";
        res.message = "性价比做饭未完成：「" + pantry.dish_name +
                      "」无法获取最佳收益，请先将熟练度提升至完美。";
        ctx.emit_log(res.message);
        return res;
    }

    if (pantry.units_by_slot.empty()) {
        res.ok = false;
        res.stop_reason = "no_slot_data";
        res.message = "性价比做饭未完成：没有「" + pantry.dish_name + "」的槽位资料。";
        ctx.emit_log(res.message);
        return res;
    }

    // 过滤各槽位允许使用的食材分档与星级上限，并构造 twice 集合（only_choice | 无星级自动续料）。
    std::vector<std::vector<std::string>> raw_accepts = pantry.slot_accepts;
    if (raw_accepts.size() != pantry.units_by_slot.size()) {
        raw_accepts.clear();
        raw_accepts.reserve(pantry.units_by_slot.size());
        for (const auto& slot_units : pantry.units_by_slot) {
            std::vector<std::string> names;
            std::set<std::string> seen;
            for (const auto& u : slot_units) {
                if (seen.insert(u.name).second) {
                    names.push_back(u.name);
                }
            }
            raw_accepts.push_back(std::move(names));
        }
    }

    std::set<std::string> twice = value_cook_only_choice(raw_accepts);
    std::vector<std::vector<ValueUnit>> filtered_slots;
    filtered_slots.reserve(pantry.units_by_slot.size());

    for (std::size_t idx = 0; idx < pantry.units_by_slot.size(); ++idx) {
        std::vector<std::string> slot_names;
        std::set<std::string> seen_names;
        for (const auto& u : pantry.units_by_slot[idx]) {
            if (seen_names.insert(u.name).second) {
                slot_names.push_back(u.name);
            }
        }
        const auto tier_filter = filter_allowed_by_tier(slot_names, tiers, kind_limits);
        const std::set<std::string> allowed_names(tier_filter.names.begin(), tier_filter.names.end());
        if (tier_filter.forced && !tier_filter.names.empty()) {
            ctx.emit_log("第 " + std::to_string(idx + 1) +
                         " 格不收放开的食材，使用其最容易得到的一档。");
        }

        std::vector<ValueUnit> units;
        for (const auto& raw_u : pantry.units_by_slot[idx]) {
            if (allowed_names.count(raw_u.name) == 0) {
                continue;
            }
            if (raw_u.stars > cfg.max_stars) {
                continue;
            }
            ValueUnit adjusted = raw_u;
            if (const IngredientTierInfo* info = tiers.find(raw_u.name); info != nullptr) {
                adjusted.tier = info->level;
            }
            if (value_cook_stays_in_several(adjusted.starred())) {
                twice.insert(adjusted.name);
            }
            units.push_back(std::move(adjusted));
        }
        if (units.empty()) {
            res.ok = false;
            res.stop_reason = "slot_empty";
            res.message = "性价比做饭未完成：第 " + std::to_string(idx + 1) + " 格没有符合条件的可用食材。";
            ctx.emit_log(res.message);
            return res;
        }
        filtered_slots.push_back(std::move(units));
    }

    // 扣除每星级保留量 keep，生成可用库存。
    std::map<ValueUnit, int> usable_stock;
    for (const auto& [unit, count] : pantry.stock) {
        const int usable = std::max(0, count - cfg.keep);
        if (usable > 0) {
            usable_stock[unit] = usable;
        }
    }

    const auto schedule =
        build_value_cook_schedule(filtered_slots, usable_stock, least, twice, cfg.max_portions);
    res.planned_schedule = schedule;

    int plan_portions = 0;
    int plan_cost = 0;
    int plan_sale = 0;
    int plan_rounding = 0;
    bool plan_bought = false;
    for (const auto& combo : schedule) {
        plan_portions += combo.portions;
        plan_cost += combo.total_cost() * combo.portions;
        plan_sale += combo.sale() * combo.portions;
        plan_rounding += combo.rounding() * combo.portions;
        for (const auto& u : combo.units) {
            if (u.bought > 0) {
                plan_bought = true;
            }
        }
    }

    if (!schedule.empty()) {
        ctx.emit_log("搭配方案" +
                     std::string(cfg.max_portions > 0 ? "" : "（做到没有划算的搭配为止）") +
                     "：" + std::to_string(schedule.size()) + " 种搭配，共 " +
                     format_takings_summary(plan_portions, plan_cost, plan_sale, plan_rounding, plan_bought) +
                     "。");
        const std::size_t shown = std::min(schedule.size(), kMaxPlanLogLines);
        for (std::size_t i = 0; i < shown; ++i) {
            ctx.emit_log(std::to_string(i + 1) + ". " + format_value_combo_summary(schedule[i]) +
                         "× " + std::to_string(schedule[i].portions) + " 份");
        }
        if (schedule.size() > kMaxPlanLogLines) {
            ctx.emit_log("……还有 " + std::to_string(schedule.size() - kMaxPlanLogLines) + " 种搭配");
        }
    }

    if (cfg.preview) {
        res.preview_only = true;
        res.portions_completed = plan_portions;
        res.total_cost = plan_cost;
        res.total_sale = plan_sale;
        res.total_rounding_tenths = plan_rounding;
        res.used_bought_ingredient = plan_bought;
        if (schedule.empty()) {
            log_looser_threshold_hints(ctx, filtered_slots, usable_stock, least, twice);
            res.stop_reason = "no_pair";
            res.message = "性价比做饭结束：没有划算的搭配了。";
        } else {
            res.stop_reason = "preview_done";
            res.message = "性价比做饭结束：只看方案，没有做菜。";
        }
        ctx.emit_log(res.message);
        return res;
    }

    if (schedule.empty()) {
        log_looser_threshold_hints(ctx, filtered_slots, usable_stock, least, twice);
        res.ok = true;
        res.stop_reason = "no_pair";
        res.message = "性价比做饭结束：没有划算的搭配了。";
        ctx.emit_log(res.message);
        return res;
    }

    if (ctx.frames == nullptr || ctx.touch == nullptr || ctx.clock == nullptr || ctx.mapper == nullptr) {
        res.ok = false;
        res.stop_reason = "stove_unavailable";
        res.message = "性价比做饭未完成：缺少灶台触控或截帧依赖，无法执行选格换料。";
        ctx.emit_log(res.message);
        return res;
    }

    MobileCookingVision loaded_vision;
    const MobileCookingVision* vision = vision_override;
    if (vision == nullptr) {
        if (ctx.resolver == nullptr) {
            res.ok = false;
            res.stop_reason = "vision_unavailable";
            res.message = "性价比做饭未完成：缺少资源解析器，无法加载烹饪视觉模板。";
            ctx.emit_log(res.message);
            return res;
        }
        const auto load_res = loaded_vision.load_from_resolver(*ctx.resolver);
        if (!load_res.ok() || !loaded_vision.auto_cook_ready()) {
            res.ok = false;
            res.stop_reason = "vision_unavailable";
            res.message = "性价比做饭未完成：缺少自动烹饪识别模板，任务无法启动。";
            ctx.emit_log(res.message);
            return res;
        }
        vision = &loaded_vision;
    }

    return execute_value_cook_on_stove(
        ctx, cfg, *vision, filtered_slots, raw_accepts, std::move(usable_stock), least, twice, std::move(res));
}

} // namespace

// ---- 移动端选格列表公开辅助接口 ----

bool is_value_cook_slot_picker_open(TaskContext& ctx,
                                    const ImageView& frame_bgr,
                                    const CoordMapper& mapper) {
    if (frame_bgr.empty() || frame_bgr.channels() < 3) return false;
    if (ctx.ocr != nullptr) {
        const Rect title_roi = mapper.map_roi(kSlotPickerTitleRoi720).clamped(frame_bgr.width(), frame_bgr.height());
        if (!title_roi.empty()) {
            std::string title;
            for (const auto& h : ctx.ocr->recognize(frame_bgr, title_roi)) {
                title += h.text;
            }
            const std::string norm = common::compact_ascii_ws(normalize_zh_ocr(title));
            if (norm.find("需放入") != std::string::npos || norm.find("菜谱需要") != std::string::npos) {
                return true;
            }
        }
    }
    // 无 OCR 或标题淡入时，复用 4 列选格底盘色块与奶油底纸几何特征判定。
    const auto cells = scan_value_cook_picker_page(ctx, frame_bgr, mapper, nullptr);
    return !cells.empty();
}

std::vector<ValueCookPickerCell> scan_value_cook_picker_page(
    TaskContext& ctx,
    const ImageView& frame_bgr,
    const CoordMapper& mapper,
    const BackpackItemRecognizer* recognizer) {
    std::vector<ValueCookPickerCell> out;
    if (frame_bgr.empty() || frame_bgr.channels() < 3) return out;

    const double s = std::max(0.25, mapper.scale());
    const bool use_neural =
        (recognizer != nullptr) && recognizer->ready() && !recognizer->circuit_open();
    const int ring_r_lo = std::max(6, static_cast<int>(std::lround(22.0 * s)));
    const int ring_r_hi = std::max(ring_r_lo + 2, static_cast<int>(std::lround(30.0 * s)));
    const int neural_side = std::max(16, static_cast<int>(std::lround(64.0 * s)));

    BagNumberOcrFn num_ocr = [&](const ImageView& padded, const Rect& roi) -> std::pair<std::string, double> {
        if (ctx.ocr == nullptr || padded.empty() || roi.empty()) return {{}, 0.0};
        std::string text;
        double best_score = 0.0;
        for (const auto& h : ctx.ocr->recognize(padded, roi, OcrOptions{.only_rec = true})) {
            text += h.text;
            best_score = std::max(best_score, h.score);
        }
        return {text, best_score};
    };

    std::vector<std::array<double, 3>> ring_px;
    ring_px.reserve(512);

    for (int r = 0; r < kSlotPickerVisibleRows; ++r) {
        const double y720 = kSlotPickerFirstRowY720 + static_cast<double>(r) * kSlotPickerRowPitch720;
        for (int c = 0; c < 4; ++c) {
            const Point pt = mapper.map_point({Anchor::TopLeft, kSlotPickerCols720[static_cast<std::size_t>(c)], y720});
            if (pt.x - ring_r_hi < 0 || pt.x + ring_r_hi >= frame_bgr.width() ||
                pt.y - ring_r_hi < 0 || pt.y + ring_r_hi >= frame_bgr.height()) {
                continue;
            }

            ring_px.clear();
            double paper_diff_sum = 0.0;
            int paper_cnt = 0;
            for (int dy = -ring_r_hi; dy <= ring_r_hi; dy += 2) {
                for (int dx = -ring_r_hi; dx <= ring_r_hi; dx += 2) {
                    const int d2 = dx * dx + dy * dy;
                    if (d2 < ring_r_lo * ring_r_lo || d2 > ring_r_hi * ring_r_hi) continue;
                    const std::uint8_t* p = frame_bgr.ptr(pt.x + dx, pt.y + dy);
                    ring_px.push_back({static_cast<double>(p[0]), static_cast<double>(p[1]), static_cast<double>(p[2])});
                    paper_diff_sum += static_cast<double>(std::abs(static_cast<int>(p[0]) - 212) +
                                                          std::abs(static_cast<int>(p[1]) - 234) +
                                                          std::abs(static_cast<int>(p[2]) - 236)) /
                                      3.0;
                    ++paper_cnt;
                }
            }
            if (ring_px.empty()) continue;

            const MobileIngredientSlot bg = MobileCookingVision::classify_slot_bg_pixels(ring_px);
            const double mean_paper_diff = (paper_cnt > 0) ? (paper_diff_sum / static_cast<double>(paper_cnt)) : 0.0;
            // 无有效品质底环且与奶油列表底纸几乎一致时视为空格。
            if (bg.rarity == MobileCookSlotRarity::Unknown && mean_paper_diff < 10.0) {
                continue;
            }
            // 未命中任何品质底色且不是高饱和异常色（过滤空背景噪声）。
            if (bg.rarity == MobileCookSlotRarity::Unknown && bg.chromatic_other_ratio < 0.25) {
                continue;
            }

            ValueCookPickerCell cell{};
            cell.col = c;
            cell.row = r;
            cell.center = pt;
            cell.rarity = bg.rarity;
            cell.greyed = is_picker_cell_greyed(frame_bgr, pt, s);
            cell.has_minus_badge = detect_picker_minus_badge(frame_bgr, pt, s, cell.minus_pt);

            const Image crop64 = extract_picker_cell_64(frame_bgr, pt, s);
            if (!crop64.empty()) {
                cell.stars = detect_creature_stars(crop64.view());
                cell.count = read_bag_number(crop64.view(), num_ocr);
            }

            if (use_neural) {
                const Rect crop = Rect{
                    pt.x - neural_side / 2,
                    pt.y - neural_side / 2,
                    neural_side,
                    neural_side,
                }.clamped(frame_bgr.width(), frame_bgr.height());
                if (!crop.empty()) {
                    if (const auto emb = recognizer->extract_embedding(frame_bgr, crop); emb.has_value()) {
                        cell.rarity = MobileCookingVision::fuse_slot_rarity_fail_closed(cell.rarity, *emb);
                        if (recognizer->bank_ready()) {
                            BackpackScanOptions opts{};
                            opts.tabs = {"Creatures", "Consumables", "Planting"};
                            opts.exclude_cards = true;
                            const BackpackBankMatch m = recognizer->bank().match(emb->emb.data(), opts);
                            if (m.confidence == BackpackMatchConfidence::High || m.top1_cos >= 0.78f) {
                                cell.item_id = m.item_id;
                                cell.name = m.canonical_name;
                            }
                        }
                    }
                }
            }

            out.push_back(std::move(cell));
        }
    }
    return out;
}

bool value_cook_picker_cell_allowed(const ValueCookPickerCell& cell,
                                    const ValueCookConfig& cfg,
                                    int required_portions,
                                    std::string* blocked_reason_out) noexcept {
    auto block = [&](const char* reason) -> bool {
        if (blocked_reason_out != nullptr) *blocked_reason_out = reason;
        return false;
    };
    if (cell.greyed) return block("greyed_slot");
    if (cell.rarity == MobileCookSlotRarity::Radiant) return block("radiant_slot");
    if (cell.rarity == MobileCookSlotRarity::Unknown) return block("unknown_slot");
    if (!is_slot_rarity_allowed(cell.rarity, cfg.max_quality)) {
        switch (cell.rarity) {
        case MobileCookSlotRarity::Gold: return block("gold_slot");
        case MobileCookSlotRarity::Purple: return block("purple_slot");
        case MobileCookSlotRarity::Blue: return block("blue_slot");
        default: return block("unknown_slot");
        }
    }
    if (cell.stars > cfg.max_stars) return block("star_limit_exceeded");
    const int need = std::max(1, required_portions);
    if (cfg.keep > 0) {
        if (!cell.count.has_value() || *cell.count < cfg.keep + need) {
            return block("keep_reserve_guard");
        }
    }
    return true;
}

// ---- ValueCookConfig ----

std::optional<int> ValueCookConfig::least_tenths() const noexcept {
    if (least == "best") return kValueCookLeastBest;
    if (least == "good") return kValueCookLeastGood;
    if (least == "even") return kValueCookLeastEven;
    return std::nullopt;
}

ValueCookConfig ValueCookConfig::from_json(const JsonValue& obj) {
    ValueCookConfig cfg{};
    if (!obj.is_object()) {
        cfg.valid = false;
        cfg.invalid_reason = "config_not_object";
        return cfg;
    }

    auto fail = [&](std::string reason) {
        if (cfg.valid) {
            cfg.valid = false;
            cfg.invalid_reason = std::move(reason);
        }
    };

    if (const auto* v = obj.find("least"); v != nullptr) {
        if (!v->is_string()) {
            fail("invalid_least");
        } else {
            const std::string norm = to_lower_ascii(trim_ascii(v->as_string()));
            if (norm == "best" || norm == "good" || norm == "even") {
                cfg.least = norm;
            } else {
                fail("unknown_least:" + v->as_string());
            }
        }
    }

    const JsonValue* portions_val = obj.find("max_portions");
    if (portions_val == nullptr) {
        portions_val = obj.find("portions");
    }
    if (portions_val != nullptr) {
        const auto parsed = parse_non_negative_int(*portions_val);
        if (!parsed.has_value()) {
            fail("invalid_max_portions");
        } else {
            cfg.max_portions = *parsed;
        }
    }

    auto parse_kind_tier = [&](const char* key, std::string& target) {
        if (const auto* v = obj.find(key); v != nullptr) {
            if (!v->is_string()) {
                fail(std::string("invalid_") + key);
            } else {
                const std::string t = trim_ascii(v->as_string());
                if (t.empty()) {
                    fail(std::string("empty_") + key);
                } else {
                    target = t;
                }
            }
        }
    };
    parse_kind_tier("fruit", cfg.fruit);
    parse_kind_tier("vegetable", cfg.vegetable);
    parse_kind_tier("fish", cfg.fish);
    parse_kind_tier("flower", cfg.flower);

    if (const auto* v = obj.find("max_quality"); v != nullptr) {
        if (!v->is_string()) {
            fail("invalid_max_quality");
        } else {
            const auto q = parse_strict_quality(v->as_string());
            if (!q.has_value()) {
                fail("unknown_max_quality:" + v->as_string());
            } else {
                cfg.max_quality = *q;
            }
        }
    }

    if (const auto* v = obj.find("max_stars"); v != nullptr) {
        const auto parsed = parse_non_negative_int(*v);
        if (!parsed.has_value() || *parsed < 1 || *parsed > 3) {
            fail("invalid_max_stars");
        } else {
            cfg.max_stars = *parsed;
        }
    }

    if (const auto* v = obj.find("keep"); v != nullptr) {
        const auto parsed = parse_non_negative_int(*v);
        if (!parsed.has_value()) {
            fail("invalid_keep");
        } else {
            cfg.keep = *parsed;
        }
    }

    if (const auto* v = obj.find("preview"); v != nullptr) {
        const auto parsed = parse_bool_option(*v);
        if (!parsed.has_value()) {
            fail("invalid_preview");
        } else {
            cfg.preview = *parsed;
        }
    }

    return cfg;
}

ValueCookConfig ValueCookConfig::from_json(std::string_view json_text) {
    const std::string trimmed = trim_ascii(json_text);
    if (trimmed.empty()) {
        return ValueCookConfig{};
    }
    auto parsed = parse_json(trimmed);
    if (!parsed.ok()) {
        ValueCookConfig cfg{};
        cfg.valid = false;
        cfg.invalid_reason = "invalid_json";
        return cfg;
    }
    return from_json(parsed.value);
}

ValueCookConfig ValueCookConfig::from_json(const char* json_text) {
    return from_json(json_text != nullptr ? std::string_view(json_text) : std::string_view{});
}

ValueCookConfig ValueCookConfig::from_json(const std::string& json_text) {
    return from_json(std::string_view(json_text));
}

// ---- 配置校验与任务执行 ----

bool validate_value_cook_config(const ValueCookConfig& cfg,
                                const IngredientTierTable& tiers,
                                std::map<std::string, int>* kind_limits_out,
                                std::string* error_out) {
    if (!cfg.valid) {
        if (error_out != nullptr) {
            *error_out = "任务选项不合法（" + cfg.invalid_reason + "）";
        }
        return false;
    }
    if (!cfg.least_tenths().has_value()) {
        if (error_out != nullptr) {
            *error_out = "凑整要求「" + cfg.least + "」无法识别";
        }
        return false;
    }
    if (cfg.max_portions < 0) {
        if (error_out != nullptr) {
            *error_out = "最大份数不能为负数";
        }
        return false;
    }
    if (cfg.max_stars < 1 || cfg.max_stars > 3) {
        if (error_out != nullptr) {
            *error_out = "可用星级必须在 1..3 之间";
        }
        return false;
    }
    if (cfg.keep < 0) {
        if (error_out != nullptr) {
            *error_out = "保留个数不能为负数";
        }
        return false;
    }

    std::map<std::string, int> limits;
    const std::pair<const char*, const std::string&> kinds[4] = {
        {"fruit", cfg.fruit},
        {"vegetable", cfg.vegetable},
        {"fish", cfg.fish},
        {"flower", cfg.flower},
    };
    for (const auto& [kind, tier_id] : kinds) {
        const auto lvl = tiers.resolve_kind_limit(kind, tier_id);
        if (!lvl.has_value()) {
            if (error_out != nullptr) {
                *error_out = "「" + kind_display_name(kind) + "放开到」的「" + tier_id + "」无法识别";
            }
            return false;
        }
        limits[kind] = *lvl;
    }

    if (kind_limits_out != nullptr) {
        *kind_limits_out = std::move(limits);
    }
    return true;
}

ValueCookTaskResult run_value_cook_task(TaskContext& ctx,
                                        const ValueCookConfig& cfg,
                                        const MobileCookingVision* vision_override) {
    ValueCookTaskResult res{};

    if (!cfg.valid) {
        res.ok = false;
        res.stop_reason = "invalid_config";
        res.message = "性价比做饭未启动：任务选项存在不合法配置（" + cfg.invalid_reason + "）。";
        ctx.emit_log(res.message);
        return res;
    }
    if (ctx.should_stop()) {
        res.ok = false;
        res.stop_reason = "manual_stop";
        res.message = "性价比做饭已停止。";
        ctx.emit_log(res.message);
        return res;
    }

    const auto tiers_res = load_ingredient_tiers_from_resolver(ctx.resolver);
    if (!tiers_res.ok()) {
        res.ok = false;
        res.stop_reason = "tiers_missing";
        res.message = "性价比做饭未启动：缺少或无法解析食材分档表 ingredient_tiers.json（" +
                      tiers_res.error + "）。";
        ctx.emit_log(res.message);
        return res;
    }

    std::map<std::string, int> kind_limits;
    std::string cfg_error;
    if (!validate_value_cook_config(cfg, tiers_res.value, &kind_limits, &cfg_error)) {
        res.ok = false;
        res.stop_reason = "invalid_config";
        res.message = "性价比做饭未启动：" + cfg_error + "。";
        ctx.emit_log(res.message);
        return res;
    }

    const int least = *cfg.least_tenths();
    ctx.emit_log("性价比做饭已启动：每份凑整至少 " + format_value_cook_signed_tenths(least) +
                 "，品质上限 " + std::string(cook_max_quality_to_string(cfg.max_quality)) +
                 "，星级上限 " + std::to_string(cfg.max_stars) + "★" +
                 (cfg.keep > 0 ? ("，各星级保留 " + std::to_string(cfg.keep) + " 个") : "") +
                 (cfg.max_portions > 0 ? ("，最多做 " + std::to_string(cfg.max_portions) + " 份")
                                       : "，做到没有划算搭配为止") +
                 "。");

    if (cfg.pantry.has_value()) {
        return run_pantry_value_cook(ctx, cfg, tiers_res.value, kind_limits, least, vision_override);
    }

    // 实时灶台模式：先校验截帧/映射/模板与当前灶台槽位品质，失败即闭合退出，不盲目点击。
    if (ctx.frames == nullptr || ctx.clock == nullptr || ctx.mapper == nullptr ||
        (!cfg.preview && ctx.touch == nullptr)) {
        res.ok = false;
        res.stop_reason = "stove_unavailable";
        res.message = "性价比做饭未完成：缺少灶台运行依赖，无法检测当前烹饪界面。";
        ctx.emit_log(res.message);
        return res;
    }

    MobileCookingVision loaded_vision;
    const MobileCookingVision* vision = vision_override;
    if (vision == nullptr) {
        if (ctx.resolver == nullptr) {
            res.ok = false;
            res.stop_reason = "vision_unavailable";
            res.message = "性价比做饭未完成：缺少资源解析器，无法加载烹饪视觉模板。";
            ctx.emit_log(res.message);
            return res;
        }
        const auto load_res = loaded_vision.load_from_resolver(*ctx.resolver);
        if (!load_res.ok() || !loaded_vision.auto_cook_ready()) {
            res.ok = false;
            res.stop_reason = "vision_unavailable";
            res.message = "性价比做饭未完成：缺少自动烹饪识别模板，任务无法启动。";
            ctx.emit_log(res.message);
            return res;
        }
        vision = &loaded_vision;
    }

    auto frame_res = ctx.frames->capture();
    if (!frame_res.ok() || frame_res.value.empty()) {
        res.ok = false;
        res.stop_reason = "capture_failed";
        res.message = "性价比做饭未完成：灶台画面截帧失败。";
        ctx.emit_log(res.message);
        return res;
    }
    const ImageView fv = frame_res.value.view();

    const auto cook_btn = vision->detect_cook_button(fv, *ctx.mapper);
    if (!cook_btn.has_value()) {
        res.ok = false;
        res.stop_reason = "stove_not_found";
        res.message = "性价比做饭未完成：未检测到灶台烹饪界面，请选中一道「完美」菜谱后重试。";
        ctx.emit_log(res.message);
        return res;
    }
    if (!cook_btn->enabled) {
        res.ok = false;
        res.stop_reason = "ingredients_exhausted";
        res.message = "性价比做饭结束：当前灶台食材不足或「开始烹饪」不可用。";
        ctx.emit_log(res.message);
        return res;
    }

    const BackpackItemRecognizer* bp =
        (ctx.coastal_ai != nullptr) ? ctx.coastal_ai->resolve_backpack_item_recognizer(ctx.resolver) : nullptr;
    const auto slot_report =
        MobileCookingVision::inspect_slots(fv, *ctx.mapper, cfg.max_quality, cook_btn, bp);
    if (!slot_report.allowed) {
        res.ok = false;
        res.stop_reason = slot_report.blocked_reason;
        res.message = "性价比做饭未完成：灶台右侧槽位校验未通过（" + slot_report.blocked_reason + "）。";
        ctx.emit_log(res.message);
        return res;
    }

    if (cfg.preview) {
        res.ok = true;
        res.preview_only = true;
        res.stop_reason = "preview_done";
        res.message = "性价比做饭预览完成：已核验灶台界面（" +
                      std::to_string(slot_report.slots.size()) + " 个食材槽位）与食材分档配置，未执行烹饪。";
        ctx.emit_log(res.message);
        return res;
    }

    // 非预览实时灶台模式：先核验熟练度并逐格打开移动端选格列表读取可用食材库存，随后按最优凑整方案自动换料并开火。
    const auto surveyed = survey_live_stove_pantry(ctx, cfg, *vision, fv, slot_report, tiers_res.value, bp);
    if (!surveyed.ok) {
        res.ok = false;
        res.stop_reason = surveyed.stop_reason;
        res.message = surveyed.message;
        ctx.emit_log(res.message);
        return res;
    }

    ValueCookConfig exec_cfg = cfg;
    exec_cfg.pantry = surveyed.pantry;
    return run_pantry_value_cook(ctx, exec_cfg, tiers_res.value, kind_limits, least, vision);
}

} // namespace petit
