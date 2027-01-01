#include "petit/harvest_toast_ocr.hpp"

#include <algorithm>
#include <array>
#include <atomic>
#include <cctype>
#include <chrono>
#include <cmath>
#include <limits>

#include "petit/common/runtime/telemetry.hpp"
#include "petit/common/text/ascii_str.hpp"
#include "petit/exploration_vision.hpp"
#include "petit/json_lite.hpp"
#include "petit/perception/onnx/backpack_item_recognizer.hpp"
#include "petit/resource_resolver.hpp"

namespace petit {

namespace {

bool contains_ci(std::string_view haystack, std::string_view needle_lower) {
    return common::to_lower_ascii(haystack).find(needle_lower) != std::string::npos;
}

bool is_creatures_tab(std::string_view tab) {
    return common::to_lower_ascii(common::trim_ascii_view(tab)) == "creatures";
}

bool is_gain_toast_cue_text(std::string_view text) {
    if (text.empty()) return false;
    if (HarvestToastOcr::is_trailing_qty_text(text) || HarvestToastOcr::is_new_catch_text(text) ||
        HarvestToastOcr::is_radiant_text(text)) {
        return true;
    }
    return text.find("x1") != std::string_view::npos ||
           text.find("X1") != std::string_view::npos ||
           text.find("×1") != std::string_view::npos ||
           text.find("+1") != std::string_view::npos ||
           text.find("＋1") != std::string_view::npos ||
           text.find("获得") != std::string_view::npos ||
           text.find("捕获") != std::string_view::npos ||
           text.find("新收录") != std::string_view::npos ||
           text.find("已存入") != std::string_view::npos;
}

void sort_hits_reading_order(std::vector<OcrHit>& hits) {
    std::sort(hits.begin(), hits.end(), [](const OcrHit& a, const OcrHit& b) {
        const int ya = a.box.y + a.box.h / 2;
        const int yb = b.box.y + b.box.h / 2;
        if (std::abs(ya - yb) > 14) return ya < yb;
        return a.box.x < b.box.x;
    });
}

// 聚类 OCR 行为非好友行中心纵坐标列表（由下到上，最新 Toast 优先）并标记是否全部为好友行。
struct ToastRowSummary {
    std::vector<int> non_friend_row_cys;
    bool saw_any_valid_row = false;
    bool all_rows_friend = false;
    bool saw_gain_cue = false;
};

ToastRowSummary summarize_toast_rows(const std::vector<OcrHit>& hits,
                                     double min_ocr_score,
                                     double scale) {
    ToastRowSummary out{};
    struct RowItem {
        int cy = 0;
        int bx = 0;
        int bh = 0;
        std::string text;
    };
    const int merge_tol = std::max(4, static_cast<int>(std::lround(10.0 * std::max(0.25, scale))));
    std::vector<std::vector<RowItem>> rows;
    for (const auto& h : hits) {
        const std::string t = common::trim_ascii(h.text);
        if (t.empty() || h.score < min_ocr_score) continue;
        const int cy = h.box.y + h.box.h / 2;
        bool placed = false;
        for (auto& grp : rows) {
            if (std::abs(grp.front().cy - cy) <= merge_tol) {
                grp.push_back(RowItem{cy, h.box.x, h.box.h, t});
                placed = true;
                break;
            }
        }
        if (!placed) {
            rows.push_back({RowItem{cy, h.box.x, h.box.h, t}});
        }
    }
    if (rows.empty()) return out;
    out.saw_any_valid_row = true;

    std::sort(rows.begin(), rows.end(), [](const auto& a, const auto& b) {
        return a.front().cy > b.front().cy;
    });
    for (auto& grp : rows) {
        std::sort(grp.begin(), grp.end(), [](const RowItem& a, const RowItem& b) {
            return a.bx < b.bx;
        });
    }

    std::vector<bool> skip_row(rows.size(), false);
    const double s = std::max(0.25, scale);
    const double dy_min = 12.0 * s;
    const double dy_max = 28.0 * s;
    const double bx_tol = 36.0 * s;
    for (std::size_t i = 0; i < rows.size(); ++i) {
        const auto& main_item = rows[i].front();
        if (!HarvestToastOcr::has_friend_subline_in_slot(hits, main_item.bx, main_item.cy, main_item.bh, scale)) {
            continue;
        }
        skip_row[i] = true;
        for (std::size_t j = 0; j < rows.size(); ++j) {
            if (i == j) continue;
            const auto& sub_item = rows[j].front();
            const double dy = static_cast<double>(sub_item.cy - main_item.cy);
            if (dy >= dy_min && dy <= dy_max && std::abs(sub_item.bx - main_item.bx) <= bx_tol) {
                skip_row[j] = true;
            }
        }
    }

    const int min_row_gap = std::max(10, static_cast<int>(std::lround(18.0 * s)));
    for (std::size_t i = 0; i < rows.size(); ++i) {
        if (skip_row[i]) continue;
        for (const auto& item : rows[i]) {
            if (is_gain_toast_cue_text(item.text)) {
                out.saw_gain_cue = true;
            }
        }
        const int cy = rows[i].front().cy;
        bool near_existing = false;
        for (int existing_cy : out.non_friend_row_cys) {
            if (std::abs(existing_cy - cy) < min_row_gap) {
                near_existing = true;
                break;
            }
        }
        if (!near_existing) {
            out.non_friend_row_cys.push_back(cy);
        }
    }
    out.all_rows_friend = out.saw_any_valid_row && out.non_friend_row_cys.empty();
    return out;
}

Rect build_row_icon_roi(const CoordMapper& mapper,
                        int frame_w,
                        int frame_h,
                        int row_cy_px) {
    const Rect base_icon = HarvestToastOcr::toast_icon_roi(mapper, 411.0);
    const int side = std::max(16, base_icon.w);
    const int top_y = row_cy_px - side / 2;
    return Rect{base_icon.x, top_y, side, side}.clamped(frame_w, frame_h);
}

Image clone_view(const ImageView& v) {
    if (v.empty()) return {};
    Image out(v.width(), v.height(), v.channels());
    const std::size_t row_bytes =
        static_cast<std::size_t>(v.width()) * static_cast<std::size_t>(v.channels());
    for (int y = 0; y < v.height(); ++y) {
        std::copy_n(v.row(y), row_bytes, out.row(y));
    }
    return out;
}

// 极速暗底遮罩门控（<0.05ms）：全屏领奖/展示弹窗必伴随四周半透明深暗遮罩，
// 普通明亮大世界画面直接跳过 reward_prompt/reward_title OCR，避免每拍白耗 40–80ms OCR 开销。
bool has_dimmed_modal_backdrop(const ImageView& fv, const CoordMapper& mapper) {
    if (fv.empty() || fv.channels() < 3) return false;
    const Rect r = mapper.roi("reward_prompt").clamped(fv.width(), fv.height());
    if (r.w < 24 || r.h < 16) return false;
    const int step = std::max(4, static_cast<int>(std::lround(8.0 * std::max(0.25, mapper.scale()))));
    int dark_px = 0;
    int total = 0;
    for (int y = r.y; y < r.bottom(); y += step) {
        const std::uint8_t* row = fv.row(y);
        for (int x = r.x; x < r.right(); x += step) {
            const std::uint8_t* px = row + static_cast<std::size_t>(x) * static_cast<std::size_t>(fv.channels());
            const int mx = std::max({static_cast<int>(px[0]), static_cast<int>(px[1]), static_cast<int>(px[2])});
            if (mx <= 120) ++dark_px;
            ++total;
        }
    }
    return total > 0 && (dark_px * 100 >= total * 55);
}

const BackpackItemRecognizer* resolve_effective_backpack_recognizer(
    const TaskContext& ctx,
    const BackpackItemRecognizer* override_bp) {
    if (override_bp != nullptr) {
        return (override_bp->ready() && !override_bp->circuit_open()) ? override_bp : nullptr;
    }
    if (ctx.coastal_ai == nullptr) return nullptr;
    const BackpackItemRecognizer* bp = ctx.coastal_ai->resolve_backpack_item_recognizer(ctx.resolver);
    return (bp != nullptr && bp->ready() && !bp->circuit_open()) ? bp : nullptr;
}

} // namespace

HarvestToastOcr::HarvestToastOcr(HarvestToastOcrConfig cfg) : cfg_(cfg) {}

bool HarvestToastOcr::load_default_catalog(const ResourceResolver& resolver) {
    catalog_attempted_ = true;
    auto res = catalog_.load_default(resolver);
    return res.ok() && !catalog_.empty();
}

void HarvestToastOcr::set_catalog(HarvestCatalog catalog) {
    catalog_ = std::move(catalog);
    catalog_attempted_ = true;
}

Rect HarvestToastOcr::toast_stack_roi(const CoordMapper& mapper) {
    // 上游 CATCH_TOAST_STACK_ROI = (64, 326, 450, 128) @ 1280x720，相对左下锚点 (0, 720) 偏移 (64, -394)
    const RoiSpec spec{Anchor::BottomLeft, 64.0, -394.0, 450.0, 128.0};
    return mapper.map_roi(spec).clamped(mapper.frame_width(), mapper.frame_height());
}

Rect HarvestToastOcr::toast_primary_roi(const CoordMapper& mapper) {
    // 上游 CATCH_TOAST_ROI = (64, 386, 450, 52) @ 1280x720，相对左下锚点 (0, 720) 偏移 (64, -334)
    const RoiSpec spec{Anchor::BottomLeft, 64.0, -334.0, 450.0, 52.0};
    return mapper.map_roi(spec).clamped(mapper.frame_width(), mapper.frame_height());
}

Rect HarvestToastOcr::toast_diff_roi(const CoordMapper& mapper) {
    // 主 Toast 左侧物种名核心条带 (64, 386, 216, 52) @ 1280x720，专用于前后帧新鲜度差分
    const RoiSpec spec{Anchor::BottomLeft, 64.0, -334.0, 216.0, 52.0};
    return mapper.map_roi(spec).clamped(mapper.frame_width(), mapper.frame_height());
}

Rect HarvestToastOcr::toast_icon_roi(const CoordMapper& mapper, double center_y_720) {
    // 实机标定左侧获得物品圆形图标徽章：x=22..64, y=center_y-21..center_y+21 @ 1280x720
    const double top_720 = center_y_720 - 21.0;
    const RoiSpec spec{Anchor::BottomLeft, 22.0, top_720 - 720.0, 42.0, 42.0};
    return mapper.map_roi(spec).clamped(mapper.frame_width(), mapper.frame_height());
}

double HarvestToastOcr::score_left_toast_visual(const ImageView& frame,
                                                const CoordMapper& mapper,
                                                double center_y_720) {
    if (frame.empty() || frame.channels() < 3) return 0.0;
    const double top_720 = center_y_720 - 24.0;
    const Rect r = mapper.map_roi(RoiSpec{Anchor::BottomLeft, 64.0, top_720 - 720.0, 216.0, 48.0})
                       .clamped(frame.width(), frame.height());
    if (r.w < 24 || r.h < 14) return 0.0;

    const double s = std::max(0.25, mapper.scale());
    const int step = std::max(1, static_cast<int>(std::lround(2.0 * s)));
    const int left_cut = r.x + std::max(1, r.w / 2);
    int white_px = 0;
    int left_white_px = 0;
    int dark_px = 0;
    int total = 0;
    for (int y = r.y; y < r.bottom(); y += step) {
        const std::uint8_t* row = frame.row(y);
        for (int x = r.x; x < r.right(); x += step) {
            const std::uint8_t* px = row + static_cast<std::size_t>(x) * static_cast<std::size_t>(frame.channels());
            const int b = px[0], g = px[1], rv = px[2];
            const int mx = std::max({b, g, rv});
            const int mn = std::min({b, g, rv});
            const int sat = (mx > 0) ? ((mx - mn) * 255 / mx) : 0;
            ++total;
            if (mx >= 200 && sat <= 65) {
                ++white_px;
                if (x < left_cut) ++left_white_px;
            } else if (mx <= 125) {
                ++dark_px;
            }
        }
    }
    if (total <= 0) return 0.0;
    const double white_ratio = static_cast<double>(white_px) / static_cast<double>(total);
    const double dark_ratio = static_cast<double>(dark_px) / static_cast<double>(total);
    if (white_px < 10 || left_white_px < 5 || white_ratio > 0.45 || dark_ratio < 0.22) {
        return 0.0;
    }
    return static_cast<double>(std::min(white_px, 240)) * (1.0 + dark_ratio);
}

bool HarvestToastOcr::is_fresh_left_toast(const ImageView& cur_crop,
                                          double cur_score,
                                          const ImageView& pre_crop,
                                          double pre_score) {
    if (cur_score <= 0.0) return false;
    if (pre_score <= 0.0 || pre_crop.empty()) return true;
    if (cur_crop.empty() || cur_crop.width() != pre_crop.width() || cur_crop.height() != pre_crop.height() ||
        cur_crop.channels() < 3 || pre_crop.channels() < 3) {
        return cur_score >= pre_score + 15.0;
    }

    double sum_l1 = 0.0;
    int total = 0;
    int white_union = 0;
    int white_xor = 0;
    for (int y = 0; y < cur_crop.height(); y += 2) {
        const std::uint8_t* cr = cur_crop.row(y);
        const std::uint8_t* pr = pre_crop.row(y);
        for (int x = 0; x < cur_crop.width(); x += 2) {
            const int cb = cr[x * cur_crop.channels() + 0];
            const int cg = cr[x * cur_crop.channels() + 1];
            const int cred = cr[x * cur_crop.channels() + 2];
            const int pb = pr[x * pre_crop.channels() + 0];
            const int pg = pr[x * pre_crop.channels() + 1];
            const int pred = pr[x * pre_crop.channels() + 2];
            sum_l1 += static_cast<double>(std::abs(cb - pb) + std::abs(cg - pg) + std::abs(cred - pred)) / 3.0;
            const int cmx = std::max({cb, cg, cred});
            const int cmn = std::min({cb, cg, cred});
            const int csat = (cmx > 0) ? ((cmx - cmn) * 255 / cmx) : 0;
            const bool cwhite = (cmx >= 200 && csat <= 65);
            const int pmx = std::max({pb, pg, pred});
            const int pmn = std::min({pb, pg, pred});
            const int psat = (pmx > 0) ? ((pmx - pmn) * 255 / pmx) : 0;
            const bool pwhite = (pmx >= 200 && psat <= 65);
            if (cwhite || pwhite) ++white_union;
            if (cwhite != pwhite) ++white_xor;
            ++total;
        }
    }
    if (total <= 0) return false;
    const double mean_l1 = sum_l1 / static_cast<double>(total);
    if (mean_l1 < 8.0) return false;
    if (cur_score >= pre_score + 15.0) return true;
    const double xor_ratio = (white_union > 0) ? (static_cast<double>(white_xor) / static_cast<double>(white_union)) : 0.0;
    return white_xor >= 20 && xor_ratio >= 0.14;
}

bool HarvestToastOcr::is_radiant_text(std::string_view text) {
    if (text.empty()) return false;
    // 与 fishing_eat_rod.cpp 对齐：完整覆盖低对比度青字「焕彩」高频 OCR 形近错字，同时避免误伤含裸「炫彩」的鱼名
    static constexpr std::array<std::string_view, 34> kRadiantMarkers = {
        "焕彩个体", "煥彩个体", "焕采个体", "煥采个体",
        "换彩个体", "炫彩个体", "烷彩个体", "烧彩个体", "烁彩个体", "烛彩个体", "烦彩个体",
        "换采个体", "炫采个体", "焕彩个休", "焕彩个件", "换彩个休", "换彩个件",
        "的换彩", "的烷彩", "的烧彩", "的烁彩", "的烛彩",
        "【换彩", "（换彩", "(换彩", "[换彩", "【烷彩", "【烧彩", "【烁彩",
        "焕发了新光彩", "焕发新光彩", "焕发了新光", "换发了新光", "更好的生态让生物",
    };
    if (text.find("焕彩") != std::string_view::npos ||
        text.find("煥彩") != std::string_view::npos ||
        text.find("焕采") != std::string_view::npos ||
        text.find("煥采") != std::string_view::npos ||
        text.find("生态让生物焕") != std::string_view::npos ||
        text.find("生态让生物换") != std::string_view::npos ||
        text.find("让生物焕发") != std::string_view::npos ||
        text.find("让生物换发") != std::string_view::npos) {
        return true;
    }
    for (std::string_view mk : kRadiantMarkers) {
        if (text.find(mk) != std::string_view::npos) return true;
    }
    return contains_ci(text, "radiant");
}

bool HarvestToastOcr::has_catch_dialogue_cue(std::string_view text) {
    if (text.empty()) return false;
    if (is_radiant_text(text) || is_new_catch_text(text)) return true;
    static constexpr std::string_view kCues[] = {
        "钓到", "钓上", "捕获", "抓到", "捉到", "夹到", "捕到",
        "新收录", "新纪录", "新记录", "图鉴", "少见的", "难得一见",
    };
    for (std::string_view cue : kCues) {
        if (text.find(cue) != std::string_view::npos) return true;
    }
    return false;
}

std::string HarvestToastOcr::format_catch_display_name(const std::optional<HarvestObservation>& obs) {
    if (!obs.has_value()) {
        return "未识别名称";
    }
    std::string display;
    if (obs->matched && !obs->canonical_name.empty()) {
        display = obs->canonical_name;
    } else if (!obs->raw_text.empty()) {
        display = "待图鉴识别（" + obs->raw_text + "）";
    } else {
        display = "未识别名称";
    }
    if (obs->is_radiant) display += "【焕彩】";
    if (obs->is_new) display += "（新图鉴！）";
    if (obs->matched && obs->source == "backpack_item") display += "（模型识别）";
    return display;
}

bool HarvestToastOcr::is_new_catch_text(std::string_view text) {
    if (text.empty()) return false;
    return text.find("第一次") != std::string_view::npos ||
           text.find("首次") != std::string_view::npos ||
           text.find("初次") != std::string_view::npos ||
           text.find("新图鉴") != std::string_view::npos ||
           text.find("新圖鑑") != std::string_view::npos ||
           contains_ci(text, "first time") ||
           contains_ci(text, "my first");
}

bool HarvestToastOcr::is_trailing_qty_text(std::string_view text) {
    const std::string t = common::trim_ascii(text);
    if (t.empty()) return false;
    std::size_t i = 0;
    if (t[0] == 'x' || t[0] == 'X' || t[0] == '+') {
        i = 1;
    } else if (t.size() >= 2 && static_cast<unsigned char>(t[0]) == 0xC3 &&
               static_cast<unsigned char>(t[1]) == 0x97) {
        // UTF-8 '×'
        i = 2;
    } else {
        return false;
    }
    if (i >= t.size()) return false;
    for (; i < t.size(); ++i) {
        if (!std::isdigit(static_cast<unsigned char>(t[i]))) return false;
    }
    return true;
}

bool HarvestToastOcr::is_generic_gain_toast_line(std::string_view text) {
    // 对齐上游 #1721（Issue #1688）：从好友岛返家时备用背包转入物品会弹「获得了 <鱼> / Obtained / Received」，
    // 常驻鱼获 Toast 解析需忽略这类通用物品获得前缀，同时保留裸鱼名、显式钓获动词及赶海/捕虫物种。
    const std::string trimmed = common::trim_ascii(text);
    std::string_view sv(trimmed);
    while (sv.size() >= 3 && sv.substr(0, 3) == "\xE3\x80\x80") {
        sv.remove_prefix(3);
        while (!sv.empty() && std::isspace(static_cast<unsigned char>(sv.front()))) sv.remove_prefix(1);
    }
    if (sv.empty()) return false;

    static constexpr std::array<std::string_view, 8> kCnGenericGainPrefixes = {
        "恭喜获得了", "恭喜获得", "恭喜獲得了", "恭喜獲得",
        "获得了",     "获得",     "獲得了",     "獲得",
    };
    for (const std::string_view pfx : kCnGenericGainPrefixes) {
        if (sv.size() >= pfx.size() && sv.substr(0, pfx.size()) == pfx) {
            return true;
        }
    }

    const std::string lower = common::to_lower_ascii(sv);
    for (const std::string_view pfx : {std::string_view("obtained"), std::string_view("received")}) {
        if (lower.size() > pfx.size() && lower.compare(0, pfx.size(), pfx) == 0) {
            std::size_t pos = pfx.size();
            if (pos < lower.size() && lower[pos] == ':') ++pos;
            if (pos < lower.size() && std::isspace(static_cast<unsigned char>(lower[pos]))) {
                return true;
            }
        }
    }
    return false;
}

bool HarvestToastOcr::is_friend_catch_toast(const ImageView& frame,
                                            const CoordMapper& mapper,
                                            double center_y_720) {
    if (frame.empty() || frame.channels() < 3) return false;
    const double scale = std::max(0.25, mapper.scale());
    const int half_h = std::max(8, static_cast<int>(std::lround(20.0 * scale)));
    const int x0 = std::clamp(static_cast<int>(std::lround(68.0 * scale)), 0, frame.width() - 1);
    const int x1 = std::clamp(static_cast<int>(std::lround(220.0 * scale)), x0 + 1, frame.width());
    const int cy = static_cast<int>(std::lround(center_y_720 * scale));
    if (cy - half_h < 0 || cy + half_h + 1 > frame.height()) return false;

    const int left_x1 = std::min(x1, x0 + std::max(1, static_cast<int>(std::lround(70.0 * scale))));
    const double upper_thresh = -6.0 * scale;
    const double lower_thresh = 5.0 * scale;
    int white_px = 0;
    double white_y_sum = 0.0;
    int upper_white_px = 0;
    int lower_white_px = 0;
    int left_white_px = 0;
    std::vector<int> all_v;
    std::vector<int> sub_v;
    all_v.reserve(static_cast<std::size_t>((2 * half_h + 1) * (x1 - x0)));

    const int sub_y0 = cy + static_cast<int>(std::lround(6.0 * scale));
    const int sub_y1 = std::min(cy + half_h + 1, cy + static_cast<int>(std::lround(19.0 * scale)));

    for (int y = cy - half_h; y <= cy + half_h; ++y) {
        const std::uint8_t* row = frame.data() + y * frame.stride();
        for (int x = x0; x < x1; ++x) {
            const std::uint8_t* px = row + x * frame.channels();
            const int b = px[0], g = px[1], r = px[2];
            const int vmax = std::max({r, g, b});
            const int vmin = std::min({r, g, b});
            const int sat = vmax > 0 ? ((vmax - vmin) * 255) / vmax : 0;
            all_v.push_back(vmax);
            if (y >= sub_y0 && y < sub_y1 && x < left_x1) {
                sub_v.push_back(vmax);
            }
            if (sat < 55 && vmax > 205) {
                const double rel_y = static_cast<double>(y - cy);
                ++white_px;
                white_y_sum += rel_y;
                if (rel_y <= upper_thresh) ++upper_white_px;
                if (rel_y >= lower_thresh) ++lower_white_px;
                if (y <= cy && x < left_x1) ++left_white_px;
            }
        }
    }
    const double area_scale = scale * scale;
    const int min_white = std::max(12, static_cast<int>(std::lround(35.0 * area_scale)));
    if (white_px < min_white || all_v.empty() || sub_v.empty()) return false;

    const double white_mean_y = white_y_sum / static_cast<double>(white_px);
    const bool shifted_up =
        white_mean_y <= -4.5 * scale &&
        upper_white_px >= std::max(static_cast<int>(std::lround(25.0 * area_scale)),
                                   static_cast<int>(white_px * 0.45)) &&
        lower_white_px <= std::max(static_cast<int>(std::lround(8.0 * area_scale)),
                                   static_cast<int>(white_px * 0.08)) &&
        left_white_px >= std::max(8, static_cast<int>(std::lround(25.0 * area_scale)));
    if (!shifted_up) return false;

    std::nth_element(all_v.begin(), all_v.begin() + all_v.size() * 35 / 100, all_v.end());
    const double pill_bg_v = static_cast<double>(all_v[all_v.size() * 35 / 100]);
    std::nth_element(sub_v.begin(), sub_v.begin() + sub_v.size() * 20 / 100, sub_v.end());
    const double sub_p20 = static_cast<double>(sub_v[sub_v.size() * 20 / 100]);
    if (sub_p20 > pill_bg_v + 30.0) return false;

    const double sub_v_thresh = std::clamp(pill_bg_v + 40.0, 125.0, 195.0);
    int left_sub_px = 0;
    for (int y = sub_y0; y < sub_y1; ++y) {
        const std::uint8_t* row = frame.data() + y * frame.stride();
        for (int x = x0; x < left_x1; ++x) {
            const std::uint8_t* px = row + x * frame.channels();
            const int b = px[0], g = px[1], r = px[2];
            const int vmax = std::max({r, g, b});
            const int vmin = std::min({r, g, b});
            const int sat = vmax > 0 ? ((vmax - vmin) * 255) / vmax : 0;
            if (sat < 65 && vmax >= sub_v_thresh && vmax <= 215) {
                ++left_sub_px;
            }
        }
    }
    const int min_sub = std::max(6, static_cast<int>(std::lround(18.0 * area_scale)));
    const int max_sub = std::max(min_sub + 10, static_cast<int>(std::lround(580.0 * area_scale)));
    return left_sub_px >= min_sub && left_sub_px <= max_sub;
}

bool HarvestToastOcr::has_friend_subline_in_slot(const std::vector<OcrHit>& hits,
                                                 int main_bx,
                                                 int main_cy,
                                                 int main_bh,
                                                 double scale,
                                                 double min_sub_score) {
    const double s = std::max(0.25, scale);
    const double dy_min = 12.0 * s;
    const double dy_max = 28.0 * s;
    const double bx_tol = 36.0 * s;
    const int bh_min = std::max(4, static_cast<int>(std::lround(7.0 * s)));
    const int bh_max = std::max(bh_min + 4, static_cast<int>(std::lround(24.0 * s)));
    const int bh_pad = std::max(2, static_cast<int>(std::lround(4.0 * s)));
    for (const auto& h : hits) {
        const std::string t = common::trim_ascii(h.text);
        if (t.empty() || h.score < min_sub_score) continue;
        if (h.box.h < bh_min || h.box.h > bh_max) continue;
        const int sub_cy = h.box.y + h.box.h / 2;
        const double dy = static_cast<double>(sub_cy - main_cy);
        if (dy < dy_min || dy > dy_max) continue;
        if (std::abs(h.box.x - main_bx) > bx_tol) continue;
        if (main_bh > 0 && h.box.h > main_bh + bh_pad) continue;
        if (is_trailing_qty_text(t) || is_radiant_text(t) || is_new_catch_text(t)) continue;
        return true;
    }
    return false;
}

std::optional<HarvestObservation> HarvestToastOcr::parse_ocr_hits(const std::vector<OcrHit>& hits,
                                                                  std::string_view kind_hint,
                                                                  std::string_view source,
                                                                  double scale) const {
    struct RowItem {
        int cy = 0;
        int bx = 0;
        int bh = 0;
        std::string text;
    };
    // 对齐上游 #811：行聚类容差从 20px 收紧至 10px（按 scale 缩放），避免主行与下方 12..28px 的好友昵称副行被合并。
    const int merge_tol = std::max(4, static_cast<int>(std::lround(10.0 * std::max(0.25, scale))));
    std::vector<std::vector<RowItem>> rows;
    for (const auto& h : hits) {
        const std::string t = common::trim_ascii(h.text);
        if (t.empty() || h.score < cfg_.min_ocr_score) continue;
        const int cy = h.box.y + h.box.h / 2;
        bool placed = false;
        for (auto& grp : rows) {
            if (std::abs(grp.front().cy - cy) <= merge_tol) {
                grp.push_back(RowItem{cy, h.box.x, h.box.h, t});
                placed = true;
                break;
            }
        }
        if (!placed) {
            rows.push_back({RowItem{cy, h.box.x, h.box.h, t}});
        }
    }
    if (rows.empty()) return std::nullopt;

    // 按行中心从下到上优先（最新 Toast 位于叠层底部）
    std::sort(rows.begin(), rows.end(), [](const auto& a, const auto& b) {
        return a.front().cy > b.front().cy;
    });
    for (auto& grp : rows) {
        std::sort(grp.begin(), grp.end(), [](const RowItem& a, const RowItem& b) {
            return a.bx < b.bx;
        });
    }

    // 联机好友 Toast 过滤：同时标记主行与对应的昵称副行，防止副行本身作为未识别物种泄漏到 fallback_raw。
    std::vector<bool> skip_row(rows.size(), false);
    if (source == "toast") {
        const double s = std::max(0.25, scale);
        const double dy_min = 12.0 * s;
        const double dy_max = 28.0 * s;
        const double bx_tol = 36.0 * s;
        for (std::size_t i = 0; i < rows.size(); ++i) {
            const auto& main_item = rows[i].front();
            if (!has_friend_subline_in_slot(hits, main_item.bx, main_item.cy, main_item.bh, scale)) {
                continue;
            }
            skip_row[i] = true;
            for (std::size_t j = 0; j < rows.size(); ++j) {
                if (i == j) continue;
                const auto& sub_item = rows[j].front();
                const double dy = static_cast<double>(sub_item.cy - main_item.cy);
                if (dy >= dy_min && dy <= dy_max && std::abs(sub_item.bx - main_item.bx) <= bx_tol) {
                    skip_row[j] = true;
                }
            }
        }
    }

    std::string fallback_raw;
    bool fallback_radiant = false;
    bool fallback_new = false;

    for (std::size_t idx = 0; idx < rows.size(); ++idx) {
        if (skip_row[idx]) continue;
        auto& grp = rows[idx];
        std::string compact;
        std::string spaced;
        bool row_radiant = false;
        bool row_new = false;
        for (std::size_t i = 0; i < grp.size(); ++i) {
            if (i > 0) spaced.push_back(' ');
            spaced += grp[i].text;
            compact += grp[i].text;
            if (is_radiant_text(grp[i].text)) row_radiant = true;
            if (is_new_catch_text(grp[i].text)) row_new = true;
        }
        if (catalog_.empty()) {
            if (fallback_raw.empty()) {
                fallback_raw = compact;
                fallback_radiant = row_radiant;
                fallback_new = row_new;
            }
            continue;
        }

        bool ignored_generic_fish_transfer = false;
        for (const std::string& cand : {compact, spaced}) {
            const auto m = catalog_.match(cand, kind_hint);
            if (m.matched) {
                if (source == "toast" && m.kind == "fish" &&
                    (is_generic_gain_toast_line(compact) ||
                     (spaced != compact && is_generic_gain_toast_line(spaced)))) {
                    ignored_generic_fish_transfer = true;
                    break;
                }
                HarvestObservation obs{};
                obs.matched = true;
                obs.species_id = m.id;
                obs.canonical_name = m.canonical_name;
                obs.kind = m.kind;
                obs.rarity = m.rarity;
                obs.is_radiant = row_radiant;
                obs.is_new = row_new;
                obs.raw_text = compact;
                obs.source = std::string(source);
                return obs;
            }
        }
        if (ignored_generic_fish_transfer) {
            continue;
        }
        if (fallback_raw.empty()) {
            fallback_raw = compact;
            fallback_radiant = row_radiant;
            fallback_new = row_new;
        }
    }

    if (!cfg_.emit_unrecognized || fallback_raw.empty()) {
        return std::nullopt;
    }
    HarvestObservation unmatched{};
    unmatched.matched = false;
    unmatched.kind = kind_hint.empty() ? std::string("shore") : std::string(kind_hint);
    unmatched.rarity = "normal";
    unmatched.is_radiant = fallback_radiant;
    unmatched.is_new = fallback_new;
    unmatched.raw_text = fallback_raw;
    unmatched.source = std::string(source);
    return unmatched;
}

bool HarvestToastOcr::is_duplicate_and_mark(const std::string& dedup_key, double now_s) {
    if (dedup_key.empty()) return false;
    // 清理过期或时钟回拨条目，避免长跑内存增长与回拨卡死
    for (auto it = recent_seen_s_.begin(); it != recent_seen_s_.end();) {
        if (now_s < it->second || (now_s - it->second) > std::max(cfg_.dedup_window_s * 4.0, 30.0)) {
            it = recent_seen_s_.erase(it);
        } else {
            ++it;
        }
    }
    const auto it = recent_seen_s_.find(dedup_key);
    if (it != recent_seen_s_.end() && now_s >= it->second && (now_s - it->second) < cfg_.dedup_window_s) {
        return true;
    }
    recent_seen_s_[dedup_key] = now_s;
    return false;
}

std::optional<HarvestObservation> HarvestToastOcr::observe_pickup_result_lazy(TaskContext& ctx,
                                                                              std::string_view pickup_tag_text,
                                                                              std::string_view kind_hint,
                                                                              std::string_view session_id) {
    if (!catalog_attempted_ && catalog_.empty() && ctx.resolver != nullptr) {
        (void)load_default_catalog(*ctx.resolver);
    }
    const std::string trimmed_tag = common::trim_ascii(pickup_tag_text);
    if (!trimmed_tag.empty() && !catalog_.empty() && catalog_.match(trimmed_tag, kind_hint).matched) {
        // 标签直接命中 317 目录，零截帧零 OCR
        return observe_pickup_result(ctx, ImageView{}, pickup_tag_text, kind_hint, session_id);
    }
    if (ctx.frames != nullptr && ctx.mapper != nullptr && (ctx.ocr != nullptr || ctx.coastal_ai != nullptr) &&
        !ctx.should_stop()) {
        auto cap = ctx.frames->capture();
        if (cap.ok()) {
            return observe_pickup_result(ctx, cap.value.view(), pickup_tag_text, kind_hint, session_id);
        }
    }
    return observe_pickup_result(ctx, ImageView{}, pickup_tag_text, kind_hint, session_id);
}

std::optional<HarvestObservation> HarvestToastOcr::recognize_icon_with_backpack_model(
    const ImageView& frame,
    const Rect& icon_roi,
    const BackpackItemRecognizer* recognizer,
    std::string_view kind_hint,
    std::string_view unmatched_raw,
    bool hint_radiant,
    bool hint_new,
    float min_top1_cos,
    float min_margin) const {
    if (recognizer == nullptr || !recognizer->ready() || recognizer->circuit_open() ||
        frame.empty() || frame.channels() < 3 || catalog_.empty()) {
        return std::nullopt;
    }
    const Rect primary_crop = icon_roi.clamped(frame.width(), frame.height());
    if (primary_crop.w < 12 || primary_crop.h < 12) {
        return std::nullopt;
    }

    const BackpackPrototypeBank& bank = recognizer->bank();
    if (!bank.loaded() || !bank.has_catalog()) {
        return std::nullopt;
    }

    auto eval_crop = [&](const Rect& crop) -> std::optional<HarvestObservation> {
        if (crop.w < 10 || crop.h < 10) return std::nullopt;
        if (BackpackItemRecognizer::is_slot_likely_empty(frame, crop, 12.0f, 5.5f)) {
            return std::nullopt;
        }
        const auto emb = recognizer->extract_embedding(frame, crop);
        if (!emb.has_value()) return std::nullopt;

        const float* vec = emb->emb.data();
        const int n_cls = bank.num_classes();

        const HarvestSpecies* top1_sp = nullptr;
        float top1_cos = -2.0f;
        float top2_cos = -2.0f;
        float best_non_target_cos = -2.0f;

        for (int i = 0; i < n_cls; ++i) {
            const BackpackCatalogEntry* entry = bank.entry(i);
            if (entry == nullptr || entry->is_card) continue;
            const float* proto = bank.prototype_row(i);
            if (proto == nullptr) continue;

            float s0 = 0.0f, s1 = 0.0f, s2 = 0.0f, s3 = 0.0f;
            for (int d = 0; d < BackpackPrototypeBank::kEmbedDim; d += 4) {
                s0 += vec[d + 0] * proto[d + 0];
                s1 += vec[d + 1] * proto[d + 1];
                s2 += vec[d + 2] * proto[d + 2];
                s3 += vec[d + 3] * proto[d + 3];
            }
            const float dot = (s0 + s1) + (s2 + s3);

            const HarvestSpecies* sp = nullptr;
            if (is_creatures_tab(entry->bpp_tab)) {
                if (entry->item_id > 0) {
                    sp = catalog_.find_by_id(std::to_string(entry->item_id));
                }
                if (sp == nullptr && !entry->canonical_name.empty()) {
                    sp = catalog_.find_by_name(entry->canonical_name);
                }
            }
            const bool is_target = (sp != nullptr) && (kind_hint.empty() || sp->kind == kind_hint);
            if (is_target) {
                if (dot > top1_cos) {
                    top2_cos = top1_cos;
                    top1_cos = dot;
                    top1_sp = sp;
                } else if (dot > top2_cos) {
                    top2_cos = dot;
                }
            } else if (dot > best_non_target_cos) {
                best_non_target_cos = dot;
            }
        }

        if (top1_sp == nullptr) return std::nullopt;
        const float margin = (top2_cos > -1.5f) ? (top1_cos - top2_cos) : top1_cos;
        if (top1_cos < min_top1_cos || margin < min_margin) {
            return std::nullopt;
        }
        // Shift-Left 全局非目标否决：若非目标物品（木材/珊瑚枝/作物/料理等）相似度明显压过最佳目标物种，直接拒判防误计。
        if (best_non_target_cos > top1_cos + 0.02f) {
            return std::nullopt;
        }

        HarvestObservation obs{};
        obs.matched = true;
        obs.species_id = top1_sp->id;
        obs.canonical_name = top1_sp->name;
        obs.kind = top1_sp->kind;
        obs.rarity = top1_sp->rarity;
        const bool model_radiant =
            (emb->rarity == BackpackItemRarity::Radiant && emb->rarity_probs[4] >= 0.55f);
        obs.is_radiant = hint_radiant || model_radiant;
        obs.is_new = hint_new;
        obs.raw_text = unmatched_raw.empty() ? top1_sp->name : std::string(unmatched_raw);
        obs.source = "backpack_item";
        obs.model_top1_cos = top1_cos;
        obs.model_margin = margin;
        return obs;
    };

    if (auto hit = eval_crop(primary_crop); hit.has_value()) {
        return hit;
    }
    // 圆形 Toast 徽章四角带深色胶囊背景：若整框未过阈值，追加一次内缩 84% 正方形内芯裁剪（去外圈暗角，贴合背包方格分布）
    if (primary_crop.w >= 20 && primary_crop.h >= 20) {
        const Rect inset_crop =
            BackpackItemRecognizer::make_square_icon_crop(primary_crop, 0.5, 0.84)
                .clamped(frame.width(), frame.height());
        if (!(inset_crop == primary_crop)) {
            if (auto inset_hit = eval_crop(inset_crop); inset_hit.has_value()) {
                return inset_hit;
            }
        }
    }
    return std::nullopt;
}

std::optional<HarvestObservation> HarvestToastOcr::observe_pickup_result(
    TaskContext& ctx,
    const ImageView& frame,
    std::string_view pickup_tag_text,
    std::string_view kind_hint,
    std::string_view session_id,
    const BackpackItemRecognizer* backpack_override) {
    if (!catalog_attempted_ && catalog_.empty() && ctx.resolver != nullptr) {
        (void)load_default_catalog(*ctx.resolver);
    }

    std::optional<HarvestObservation> obs;

    // 1. 优先复用已有拾取标签文本做 0 成本目录匹配
    const std::string trimmed_tag = common::trim_ascii(pickup_tag_text);
    const bool tag_is_known_non_creature =
        !trimmed_tag.empty() && !catalog_.empty() &&
        catalog_.is_known_non_creature(HarvestCatalog::normalize_lookup_text(trimmed_tag));
    if (!trimmed_tag.empty() && !catalog_.empty()) {
        const auto m = catalog_.match(trimmed_tag, kind_hint);
        if (m.matched) {
            HarvestObservation tag_obs{};
            tag_obs.matched = true;
            tag_obs.species_id = m.id;
            tag_obs.canonical_name = m.canonical_name;
            tag_obs.kind = m.kind;
            tag_obs.rarity = m.rarity;
            tag_obs.is_radiant = is_radiant_text(trimmed_tag);
            tag_obs.is_new = is_new_catch_text(trimmed_tag);
            tag_obs.raw_text = trimmed_tag;
            tag_obs.source = "pickup_tag";
            obs = std::move(tag_obs);
        }
    }

    // 2. 若标签未命中且存在有效帧与 OCR，按需对左侧 Toast ROI 执行单次识别；文字未命中时回退背包物品模型识别生物图标
    ToastRowSummary row_summary{};
    bool primary_is_friend = false;
    if (!obs.has_value() && ctx.mapper != nullptr && !frame.empty() && !ctx.should_stop()) {
        const double scale = std::max(0.25, ctx.mapper->scale());
        primary_is_friend = is_friend_catch_toast(frame, *ctx.mapper, 411.0);
        if (ctx.ocr != nullptr && !primary_is_friend) {
            const Rect roi = toast_stack_roi(*ctx.mapper);
            if (!roi.empty()) {
                const auto hits = ctx.ocr->recognize(frame, roi);
                row_summary = summarize_toast_rows(hits, cfg_.min_ocr_score, scale);
                obs = parse_ocr_hits(hits, kind_hint, "toast", scale);
            }
        }

        const bool ocr_missed_species = (!obs.has_value() || !obs->matched);
        if (ocr_missed_species && !primary_is_friend && !row_summary.all_rows_friend && !tag_is_known_non_creature) {
            if (const BackpackItemRecognizer* bp = resolve_effective_backpack_recognizer(ctx, backpack_override);
                bp != nullptr) {
                const std::string fallback_raw = obs.has_value() ? obs->raw_text : std::string{};
                const bool hint_rad = obs.has_value() && obs->is_radiant;
                const bool hint_new = obs.has_value() && obs->is_new;

                std::optional<HarvestObservation> model_obs;
                // 优先按 OCR 检出的非好友行纵坐标对齐图标框（支持叠层上移）；每行独立校验非好友吐司
                for (int row_cy : row_summary.non_friend_row_cys) {
                    const double cy_720 = static_cast<double>(row_cy) / scale;
                    if (is_friend_catch_toast(frame, *ctx.mapper, cy_720)) continue;
                    const Rect icon_roi = build_row_icon_roi(*ctx.mapper, frame.width(), frame.height(), row_cy);
                    model_obs = recognize_icon_with_backpack_model(
                        frame, icon_roi, bp, kind_hint, fallback_raw, hint_rad, hint_new, 0.72f, 0.06f);
                    if (model_obs.has_value()) break;
                }
                // 无 OCR 文本行时，仅在主/次 Toast 槽位确有视觉信号时触发更严门限的模型兜底
                if (!model_obs.has_value() && row_summary.non_friend_row_cys.empty()) {
                    const float strict_cos = 0.78f;
                    const float strict_margin = 0.08f;
                    const Rect primary_icon = toast_icon_roi(*ctx.mapper, 411.0);
                    if (score_left_toast_visual(frame, *ctx.mapper, 411.0) > 0.0 ||
                        !BackpackItemRecognizer::is_slot_likely_empty(frame, primary_icon, 14.0f, 6.5f)) {
                        model_obs = recognize_icon_with_backpack_model(
                            frame, primary_icon, bp, kind_hint, fallback_raw, hint_rad, hint_new,
                            strict_cos, strict_margin);
                    }
                    if (!model_obs.has_value() && score_left_toast_visual(frame, *ctx.mapper, 355.0) > 0.0 &&
                        !is_friend_catch_toast(frame, *ctx.mapper, 355.0)) {
                        const Rect upper_icon = toast_icon_roi(*ctx.mapper, 355.0);
                        model_obs = recognize_icon_with_backpack_model(
                            frame, upper_icon, bp, kind_hint, fallback_raw, hint_rad, hint_new,
                            strict_cos, strict_margin);
                    }
                }
                if (model_obs.has_value()) {
                    obs = std::move(model_obs);
                }
            }
        }
    }

    // 3. 若均未命中但开启了未识别原文保留，则保留非通用交互动词的 pickup_tag 原文供后续补词
    auto is_generic_interact_verb = [](std::string_view text) {
        static constexpr std::string_view kVerbs[] = {
            "拾取", "采集", "采摘", "摇树", "挖掘", "打开", "抓取", "捕捉", "互动", "对话", "摸",
        };
        for (std::string_view v : kVerbs) {
            if (text == v) return true;
        }
        return false;
    };
    if (!obs.has_value() && cfg_.emit_unrecognized && !trimmed_tag.empty() &&
        !is_generic_interact_verb(trimmed_tag)) {
        HarvestObservation raw_obs{};
        raw_obs.matched = false;
        raw_obs.kind = kind_hint.empty() ? std::string("shore") : std::string(kind_hint);
        raw_obs.rarity = "normal";
        raw_obs.is_radiant = is_radiant_text(trimmed_tag);
        raw_obs.is_new = is_new_catch_text(trimmed_tag);
        raw_obs.raw_text = trimmed_tag;
        raw_obs.source = "pickup_tag";
        obs = std::move(raw_obs);
    }

    if (!obs.has_value()) return std::nullopt;

    const double now_s = (ctx.clock != nullptr) ? ctx.clock->now_s() : 0.0;
    const std::string dedup_key = obs->matched ? obs->species_id : obs->raw_text;
    if (ctx.clock != nullptr && is_duplicate_and_mark(dedup_key, now_s)) {
        return std::nullopt;
    }

    emit_harvest_metric(ctx, *obs, session_id);
    const std::string& pickup_raw = obs->matched ? obs->canonical_name : obs->raw_text;
    if (!pickup_raw.empty()) {
        const std::string_view pickup_src =
            (obs->kind == "shore" || obs->kind == "insect") ? std::string_view(obs->kind) : std::string_view("pickup");
        emit_pickup_metric(ctx, pickup_raw, pickup_src, 1);
    }
    return obs;
}

CatchCardSettleResult HarvestToastOcr::settle_catch_card(TaskContext& ctx,
                                                         const ImageView& initial_frame,
                                                         const CatchCardSettleOptions& opts) {
    CatchCardSettleResult res{};
    if (ctx.mapper == nullptr || ctx.should_stop()) return res;
    if (!catalog_attempted_ && catalog_.empty() && ctx.resolver != nullptr) {
        (void)load_default_catalog(*ctx.resolver);
    }

    const double scale = std::max(0.25, ctx.mapper->scale());
    const Rect stack_roi = toast_stack_roi(*ctx.mapper);
    const Rect diff_roi = toast_diff_roi(*ctx.mapper);
    const Rect dlg_roi = ctx.mapper->bottom_anchored_roi("dialogue_text", 4);

    auto emit_settled_metrics = [&](const HarvestObservation& obs) {
        if (!opts.emit_metrics) return;
        emit_harvest_metric(ctx, obs, opts.session_id);
        const std::string& pickup_raw = obs.matched ? obs.canonical_name : obs.raw_text;
        if (!pickup_raw.empty()) {
            const std::string_view pickup_src =
                (obs.kind == "shore" || obs.kind == "insect" || obs.kind == "fish")
                    ? std::string_view(obs.kind)
                    : std::string_view("pickup");
            emit_pickup_metric(ctx, pickup_raw, pickup_src, 1);
        }
    };

    auto dismiss_dialogue = [&]() {
        if (!opts.dismiss_new_catch_dialogue || ctx.touch == nullptr || ctx.clock == nullptr) return;
        const Point cont_pt = ctx.mapper->point("dialogue_continue");
        for (int k = 0; k < 4 && !ctx.should_stop(); ++k) {
            (void)ctx.touch->click(cont_pt.x, cont_pt.y);
            res.dismissed_dialogue = true;
            ctx.clock->sleep_s(0.32);
            if (ctx.should_stop() || ctx.frames == nullptr) break;
            auto cap = ctx.frames->capture();
            if (!cap.ok() || cap.value.empty()) break;
            if (ctx.hud_probe != nullptr && ctx.hud_probe->is_idle_hud(cap.value.view(), *ctx.mapper)) {
                break;
            }
            if (ctx.dialogue == nullptr || !ctx.dialogue->detect(cap.value.view(), *ctx.mapper).has_value()) {
                break;
            }
        }
    };

    auto dismiss_reward = [&]() {
        if (!opts.dismiss_reward_popup || ctx.touch == nullptr || ctx.clock == nullptr) return;
        const Point pt = ctx.mapper->has_point("reward_blank") ? ctx.mapper->point("reward_blank")
                                                               : ctx.mapper->point("reward_dismiss");
        for (int k = 0; k < 2 && !ctx.should_stop(); ++k) {
            (void)ctx.touch->click(pt.x, pt.y);
            res.dismissed_reward_popup = true;
            ctx.clock->sleep_s(0.25);
            if (ctx.should_stop() || ctx.frames == nullptr || ctx.ocr == nullptr) break;
            auto cap = ctx.frames->capture();
            if (!cap.ok() || cap.value.empty()) break;
            const Rect proi = ctx.mapper->roi("reward_prompt").clamped(cap.value.width(), cap.value.height());
            const auto phits = proi.empty() ? std::vector<OcrHit>{} : ctx.ocr->recognize(cap.value.view(), proi);
            if (!ClaimVision::is_reward_popup_prompt(phits)) break;
        }
    };

    auto handle_new_catch_dialogue = [&](const ImageView& dlg_view) -> bool {
        if (dlg_view.empty() || ctx.dialogue == nullptr) return false;
        const auto dhit = ctx.dialogue->detect(dlg_view, *ctx.mapper);
        if (!dhit.has_value() || dhit->kind == DialogueKind::Choice) return false;

        auto eval_dialogue = [&](const ImageView& v) -> std::pair<std::string, std::optional<HarvestObservation>> {
            if (ctx.ocr == nullptr || v.empty()) return {{}, std::nullopt};
            const Rect cr = dlg_roi.clamped(v.width(), v.height());
            if (cr.empty()) return {{}, std::nullopt};
            auto hits = ctx.ocr->recognize(v, cr);
            sort_hits_reading_order(hits);
            std::string joined;
            for (const auto& h : hits) {
                const std::string t = common::trim_ascii(h.text);
                if (t.empty() || h.score < cfg_.min_ocr_score) continue;
                joined += t;
            }
            if (joined.empty()) return {{}, std::nullopt};
            const bool rad = is_radiant_text(joined);
            const bool new_cue = is_new_catch_text(joined);
            if (!catalog_.empty()) {
                const auto m = catalog_.match(joined, opts.kind_hint);
                if (m.matched) {
                    HarvestObservation obs{};
                    obs.matched = true;
                    obs.species_id = m.id;
                    obs.canonical_name = m.canonical_name;
                    obs.kind = m.kind;
                    obs.rarity = m.rarity;
                    obs.is_radiant = rad;
                    obs.is_new = (!rad) || new_cue;
                    obs.raw_text = joined;
                    obs.source = "dialogue";
                    return {joined, std::move(obs)};
                }
            }
            if (has_catch_dialogue_cue(joined)) {
                HarvestObservation obs{};
                obs.matched = false;
                obs.kind = opts.kind_hint.empty() ? std::string("shore") : std::string(opts.kind_hint);
                obs.rarity = "normal";
                obs.is_radiant = rad;
                obs.is_new = (!rad) || new_cue;
                obs.raw_text = joined;
                obs.source = "dialogue";
                return {joined, std::move(obs)};
            }
            return {joined, std::nullopt};
        };

        auto [best_text, best_obs] = eval_dialogue(dlg_view);
        if (ctx.frames != nullptr && ctx.clock != nullptr && (!best_obs.has_value() || !best_obs->matched)) {
            std::string prev_text = best_text;
            int stable_polls = 0;
            for (int w = 0; w < 3 && !ctx.should_stop(); ++w) {
                ctx.clock->sleep_s(0.25);
                if (ctx.should_stop()) break;
                auto live = ctx.frames->capture();
                if (!live.ok() || live.value.empty()) break;
                const auto live_dhit = ctx.dialogue->detect(live.value.view(), *ctx.mapper);
                if (!live_dhit.has_value() || live_dhit->kind == DialogueKind::Choice) break;
                auto [cur_text, cur_obs] = eval_dialogue(live.value.view());
                if (cur_obs.has_value() && (!best_obs.has_value() || (!best_obs->matched && cur_obs->matched))) {
                    best_obs = std::move(cur_obs);
                    best_text = cur_text;
                } else if (cur_obs.has_value() && best_obs.has_value()) {
                    best_obs->is_radiant = best_obs->is_radiant || cur_obs->is_radiant;
                    best_obs->is_new = best_obs->is_new || cur_obs->is_new;
                }
                if (best_obs.has_value() && best_obs->matched) break;
                if (cur_text == prev_text) {
                    ++stable_polls;
                    if ((!cur_text.empty() && (live_dhit->kind == DialogueKind::Teardrop || stable_polls >= 2)) ||
                        (cur_text.empty() && stable_polls >= 2)) {
                        break;
                    }
                } else {
                    prev_text = cur_text;
                    stable_polls = 0;
                }
            }
        }

        if (!best_obs.has_value()) {
            return false;
        }
        res.feedback_detected = true;
        dismiss_dialogue();
        if (best_obs->matched) {
            res.observation = std::move(best_obs);
            emit_settled_metrics(*res.observation);
            return true;
        }
        // 新图鉴/焕彩对话未直接抽出物种名时保留标记，继续扫描消框后的左侧 Toast（OCR + 背包模型兜底）
        res.observation = std::move(best_obs);
        return false;
    };

    // 峰值清晰左侧 Toast 缓存（用于文字 OCR 全程未命中后，在最佳不透明帧上调用背包物品模型）
    Image best_toast_frame;
    double best_toast_score = 0.0;
    std::vector<int> best_toast_row_cys;
    bool best_toast_from_ocr_rows = false;
    std::optional<HarvestObservation> best_unmatched_obs;
    bool toast_seen = false;
    int toast_gone_streak = 0;

    auto inspect_frame = [&](const ImageView& fv, int poll_idx) -> bool {
        if (fv.empty()) return false;

        // 1. 优先处理新图鉴 / 焕彩非选项对话气泡（对齐钓鱼 settle_reel_outcome）
        if (handle_new_catch_dialogue(fv)) {
            return true;
        }

        // 2. 检查中心奖励弹窗（reward_prompt / reward_title）：仅在非空闲 HUD 或暗底模态遮罩出现时按需 OCR，
        //    普通明亮大世界帧零额外 OCR 开销；命中时识别文字或中央图标并自动关闭。
        const bool idle_hud_now =
            (ctx.hud_probe != nullptr) && ctx.hud_probe->is_idle_hud(fv, *ctx.mapper);
        const bool reward_candidate =
            (ctx.ocr != nullptr) && !idle_hud_now && (poll_idx % 2 == 0) &&
            ((ctx.hud_probe != nullptr) || has_dimmed_modal_backdrop(fv, *ctx.mapper));
        if (reward_candidate) {
            const Rect proi = ctx.mapper->roi("reward_prompt").clamped(fv.width(), fv.height());
            const Rect troi = ctx.mapper->roi("reward_title").clamped(fv.width(), fv.height());
            const auto phits = proi.empty() ? std::vector<OcrHit>{} : ctx.ocr->recognize(fv, proi);
            const auto thits = troi.empty() ? std::vector<OcrHit>{} : ctx.ocr->recognize(fv, troi);
            if (ClaimVision::is_reward_popup_prompt(phits) || ClaimVision::is_reward_popup_title(thits)) {
                res.feedback_detected = true;
                const Rect droi = ctx.mapper->roi("center_dialog").clamped(fv.width(), fv.height());
                std::optional<HarvestObservation> r_obs;
                if (!droi.empty()) {
                    const auto dhits = ctx.ocr->recognize(fv, droi);
                    r_obs = parse_ocr_hits(dhits, opts.kind_hint, "reward_popup", scale);
                }
                if ((!r_obs.has_value() || !r_obs->matched) && opts.enable_backpack_model_fallback) {
                    if (const BackpackItemRecognizer* bp =
                            resolve_effective_backpack_recognizer(ctx, opts.backpack_recognizer_override);
                        bp != nullptr) {
                        const Rect center_icon =
                            ctx.mapper->map_roi(RoiSpec{Anchor::Center, -52.0, -72.0, 104.0, 104.0})
                                .clamped(fv.width(), fv.height());
                        const std::string raw = r_obs.has_value() ? r_obs->raw_text : std::string{};
                        const bool rad = r_obs.has_value() && r_obs->is_radiant;
                        const bool nw = r_obs.has_value() && r_obs->is_new;
                        if (auto m_obs = recognize_icon_with_backpack_model(
                                fv, center_icon, bp, opts.kind_hint, raw, rad, nw, 0.74f, 0.06f);
                            m_obs.has_value()) {
                            r_obs = std::move(m_obs);
                        }
                    }
                }
                dismiss_reward();
                if (r_obs.has_value() && r_obs->matched) {
                    if (res.observation.has_value()) {
                        r_obs->is_radiant = r_obs->is_radiant || res.observation->is_radiant;
                        r_obs->is_new = r_obs->is_new || res.observation->is_new;
                    }
                    res.observation = std::move(r_obs);
                    emit_settled_metrics(*res.observation);
                    return true;
                }
            }
        }

        // 3. 左侧获得物品 Toast 卡片：好友吐司过滤 + 基线新鲜度校验 + OCR 优先命中早退
        const bool primary_friend = is_friend_catch_toast(fv, *ctx.mapper, 411.0);
        if (primary_friend) return false;

        const double vis_primary = score_left_toast_visual(fv, *ctx.mapper, 411.0);
        const double vis_upper = score_left_toast_visual(fv, *ctx.mapper, 355.0);
        const double vis_score = std::max(vis_primary, vis_upper);

        bool fresh_visual = false;
        if (vis_primary > 0.0) {
            const Rect cr = diff_roi.clamped(fv.width(), fv.height());
            const ImageView cur_crop = cr.empty() ? ImageView{} : fv.subview(cr);
            fresh_visual = is_fresh_left_toast(cur_crop, vis_primary, opts.pre_toast_crop, opts.pre_toast_score);
        } else if (vis_upper > 0.0) {
            fresh_visual = true;
        }

        if (fresh_visual) {
            toast_seen = true;
            toast_gone_streak = 0;
            res.feedback_detected = true;
            if (vis_score > best_toast_score || best_toast_frame.empty()) {
                best_toast_score = vis_score;
                best_toast_frame = clone_view(fv);
            }
        } else if (toast_seen) {
            ++toast_gone_streak;
        }

        // 若基线前已存在旧 Toast 且本帧未观察到像素刷新，跳过 OCR 防重读上一条残余吐司；
        // 其余情况（新鲜视觉吐司，或无基线/旧吐司已淡出后的偶数/首拍保底）均允许 OCR，防止低对比背景漏检。
        const bool stale_unchanged = (opts.pre_toast_score > 0.0 && vis_primary > 0.0 && !fresh_visual);
        const bool should_run_ocr =
            (ctx.ocr != nullptr) && !stack_roi.empty() && !stale_unchanged &&
            (fresh_visual || poll_idx == 0 || (poll_idx % 2 == 1));
        if (should_run_ocr) {
            const auto hits = ctx.ocr->recognize(fv, stack_roi);
            const ToastRowSummary summary = summarize_toast_rows(hits, cfg_.min_ocr_score, scale);
            if (!summary.all_rows_friend) {
                if (summary.saw_gain_cue) {
                    res.feedback_detected = true;
                }
                auto parsed = parse_ocr_hits(hits, opts.kind_hint, "toast", scale);
                if (parsed.has_value() && parsed->matched) {
                    // 合并此前新图鉴/焕彩气泡已读出的标记
                    if (res.observation.has_value()) {
                        parsed->is_radiant = parsed->is_radiant || res.observation->is_radiant;
                        parsed->is_new = parsed->is_new || res.observation->is_new;
                    }
                    res.feedback_detected = true;
                    res.observation = std::move(parsed);
                    emit_settled_metrics(*res.observation);
                    return true;
                }
                if (!summary.non_friend_row_cys.empty()) {
                    toast_seen = true;
                    toast_gone_streak = 0;
                    if (vis_score >= best_toast_score || !best_toast_from_ocr_rows) {
                        best_toast_score = std::max(best_toast_score, vis_score);
                        best_toast_frame = clone_view(fv);
                        best_toast_row_cys = summary.non_friend_row_cys;
                        best_toast_from_ocr_rows = true;
                    }
                    if (parsed.has_value() && !best_unmatched_obs.has_value()) {
                        best_unmatched_obs = std::move(parsed);
                    }
                }
            }
        }
        return false;
    };

    if (!initial_frame.empty()) {
        if (inspect_frame(initial_frame, 0)) {
            return res;
        }
    }

    if (ctx.frames != nullptr && ctx.clock != nullptr && opts.max_wait_s > 0.0 && !ctx.should_stop()) {
        const double wait_t0 = ctx.clock->now_s();
        const double max_wait = std::clamp(opts.max_wait_s, 0.0, 2.5);
        const double poll_s = std::clamp(opts.poll_interval_s, 0.05, 0.30);
        const int max_polls = std::max(1, static_cast<int>(std::ceil(max_wait / poll_s)) + 1);
        int poll_idx = initial_frame.empty() ? 0 : 1;
        for (int iter = 0; iter < max_polls && !ctx.should_stop(); ++iter) {
            const double remain = max_wait - (ctx.clock->now_s() - wait_t0);
            if (remain <= 1e-4) break;
            const double step_s = std::min(poll_s, remain);
            ctx.clock->sleep_s(step_s);
            if (ctx.should_stop()) break;
            auto cap = ctx.frames->capture();
            if (!cap.ok() || cap.value.empty()) break;
            if (inspect_frame(cap.value.view(), poll_idx++)) {
                return res;
            }
            // Toast 已弹出又淡出（连续 2 拍消失），无需空等剩余窗口，立即进入模型兜底
            if (toast_seen && toast_gone_streak >= 2) {
                break;
            }
        }
    }

    // 4. 文字 OCR 全程未命中物种名：在峰值清晰 Toast 帧（无残余旧吐司时可回退首帧）上调用背包物品模型识别圆形生物图标
    if (opts.enable_backpack_model_fallback && !ctx.should_stop()) {
        const ImageView fallback_view =
            !best_toast_frame.empty()
                ? best_toast_frame.view()
                : ((opts.pre_toast_score <= 0.0) ? initial_frame : ImageView{});
        if (!fallback_view.empty() && !is_friend_catch_toast(fallback_view, *ctx.mapper, 411.0)) {
            if (const BackpackItemRecognizer* bp =
                    resolve_effective_backpack_recognizer(ctx, opts.backpack_recognizer_override);
                bp != nullptr) {
                const std::string raw = best_unmatched_obs.has_value()
                                            ? best_unmatched_obs->raw_text
                                            : (res.observation.has_value() ? res.observation->raw_text : std::string{});
                const bool hint_rad = (best_unmatched_obs.has_value() && best_unmatched_obs->is_radiant) ||
                                      (res.observation.has_value() && res.observation->is_radiant);
                const bool hint_new = (best_unmatched_obs.has_value() && best_unmatched_obs->is_new) ||
                                      (res.observation.has_value() && res.observation->is_new);

                std::optional<HarvestObservation> model_obs;
                for (int row_cy : best_toast_row_cys) {
                    const double cy_720 = static_cast<double>(row_cy) / scale;
                    if (is_friend_catch_toast(fallback_view, *ctx.mapper, cy_720)) continue;
                    const Rect icon_roi =
                        build_row_icon_roi(*ctx.mapper, fallback_view.width(), fallback_view.height(), row_cy);
                    model_obs = recognize_icon_with_backpack_model(
                        fallback_view, icon_roi, bp, opts.kind_hint, raw, hint_rad, hint_new, 0.72f, 0.06f);
                    if (model_obs.has_value()) break;
                }
                if (!model_obs.has_value()) {
                    const float cos_thr = (toast_seen || best_toast_from_ocr_rows) ? 0.72f : 0.78f;
                    const float margin_thr = (toast_seen || best_toast_from_ocr_rows) ? 0.06f : 0.08f;
                    const Rect primary_icon = toast_icon_roi(*ctx.mapper, 411.0);
                    model_obs = recognize_icon_with_backpack_model(
                        fallback_view, primary_icon, bp, opts.kind_hint, raw, hint_rad, hint_new,
                        cos_thr, margin_thr);
                    if (!model_obs.has_value() && score_left_toast_visual(fallback_view, *ctx.mapper, 355.0) > 0.0 &&
                        !is_friend_catch_toast(fallback_view, *ctx.mapper, 355.0)) {
                        const Rect upper_icon = toast_icon_roi(*ctx.mapper, 355.0);
                        model_obs = recognize_icon_with_backpack_model(
                            fallback_view, upper_icon, bp, opts.kind_hint, raw, hint_rad, hint_new,
                            cos_thr, margin_thr);
                    }
                }
                if (model_obs.has_value()) {
                    res.feedback_detected = true;
                    res.observation = std::move(model_obs);
                    emit_settled_metrics(*res.observation);
                    return res;
                }
            }
        }
    }

    // 5. OCR 与模型均未命中时，如保留有未识别原文（用于后续补词），仍上报一次
    if (!res.observation.has_value() && best_unmatched_obs.has_value()) {
        res.observation = std::move(best_unmatched_obs);
    }
    if (res.observation.has_value() && (!res.observation->raw_text.empty() || res.observation->is_radiant)) {
        emit_settled_metrics(*res.observation);
    }
    return res;
}

CatchCardSettleResult HarvestToastOcr::settle_catch_event(TaskContext& ctx,
                                                          const ImageView& initial_frame,
                                                          const CatchCardSettleOptions& opts) {
    if (ctx.should_stop()) {
        return {};
    }
    static thread_local HarvestToastOcr s_settle_hook;
    return s_settle_hook.settle_catch_card(ctx, initial_frame, opts);
}

void HarvestToastOcr::observe_pickup_event(TaskContext& ctx,
                                           std::string_view pickup_tag_text,
                                           std::string_view kind_hint,
                                           std::string_view session_id) {
    if (ctx.should_stop() || ctx.resolver == nullptr) return;
    static thread_local HarvestToastOcr s_hook;
    (void)s_hook.observe_pickup_result_lazy(ctx, pickup_tag_text, kind_hint, session_id);
}

namespace {

std::int64_t next_monotonic_harvest_us() {
    static std::atomic<std::int64_t> s_last_us{0};
    const auto now_us = std::chrono::duration_cast<std::chrono::microseconds>(
                            std::chrono::system_clock::now().time_since_epoch())
                            .count();
    std::int64_t prev = s_last_us.load(std::memory_order_relaxed);
    while (true) {
        const std::int64_t next = std::max<std::int64_t>(now_us, prev + 1);
        if (s_last_us.compare_exchange_weak(prev, next, std::memory_order_relaxed)) {
            return next;
        }
    }
}

} // namespace

void HarvestToastOcr::emit_harvest_metric(TaskContext& ctx,
                                          const HarvestObservation& obs,
                                          std::string_view session_id,
                                          std::string_view mode) {
    if (!ctx.log) return;
    JsonValue obj = JsonValue::object();
    obj.set("phase", std::string("harvest_item"));
    obj.set("at_us", static_cast<double>(next_monotonic_harvest_us()));
    if (!mode.empty()) {
        obj.set("mode", std::string(mode));
    }
    if (obs.matched) {
        obj.set("species", obs.canonical_name);
        obj.set("species_id", obs.species_id);
    }
    if (!obs.raw_text.empty()) {
        obj.set("raw_text", obs.raw_text);
    }
    if (!obs.kind.empty()) {
        obj.set("kind", obs.kind);
    }
    if (!obs.rarity.empty()) {
        obj.set("rarity", obs.rarity);
    }
    obj.set("is_radiant", obs.is_radiant);
    obj.set("is_new", obs.is_new);
    obj.set("source", obs.source);
    if (!session_id.empty()) {
        obj.set("session_id", std::string(session_id));
    }
    common::ProtocolEmitter([&ctx](std::string_view line) { ctx.emit_log(line); }).emit_metric_json(obj);
}

void HarvestToastOcr::emit_harvest_empty_session(TaskContext& ctx, std::string_view kind) {
    if (!ctx.log || kind.empty()) return;
    JsonValue obj = JsonValue::object();
    obj.set("phase", std::string("harvest_session_reset"));
    obj.set("at_us", static_cast<double>(next_monotonic_harvest_us()));
    obj.set("kind", std::string(kind));
    obj.set("caught", false);
    obj.set("session_id", std::string("empty"));
    common::ProtocolEmitter([&ctx](std::string_view line) { ctx.emit_log(line); }).emit_metric_json(obj);
}

void HarvestToastOcr::emit_pickup_metric(TaskContext& ctx,
                                         std::string_view raw_text,
                                         std::string_view source,
                                         int quantity) {
    if (!ctx.log) return;
    const std::string trimmed = common::trim_ascii(raw_text);
    if (trimmed.empty()) return;
    JsonValue obj = JsonValue::object();
    obj.set("phase", std::string("pickup_item"));
    obj.set("at_us", static_cast<double>(next_monotonic_harvest_us()));
    obj.set("raw_text", trimmed);
    obj.set("source", source.empty() ? std::string("pickup") : std::string(source));
    obj.set("quantity", std::max(1, quantity));
    common::ProtocolEmitter([&ctx](std::string_view line) { ctx.emit_log(line); }).emit_metric_json(obj);
}

void HarvestToastOcr::emit_harvest_session_metric(TaskContext& ctx,
                                                  std::string_view phase,
                                                  const HarvestSessionMetric& metric) {
    if (!ctx.log || phase.empty() || metric.session_id.empty()) return;
    JsonValue obj = JsonValue::object();
    obj.set("phase", std::string(phase));
    obj.set("at_us", static_cast<double>(next_monotonic_harvest_us()));
    obj.set("kind", metric.kind.empty() ? std::string("shore") : metric.kind);
    obj.set("session_id", metric.session_id);
    if (!metric.task.empty()) {
        obj.set("task", metric.task);
    }
    if (!metric.nav_mode.empty()) {
        obj.set("nav_mode", metric.nav_mode);
    }
    if (!metric.status.empty()) {
        obj.set("status", metric.status);
    }
    obj.set("duration_s", std::max(0.0, metric.duration_s));
    obj.set("tongs_caught", std::max(0, metric.tongs_caught));
    obj.set("items_picked", std::max(0, metric.items_picked));
    obj.set("shells_picked", std::max(0, metric.shells_picked));
    obj.set("corals_picked", std::max(0, metric.corals_picked));
    obj.set("snowballs_blocked", std::max(0, metric.snowballs_blocked));
    obj.set("shoals_swept", std::max(0, metric.shoals_swept));
    obj.set("water_evades", std::max(0, metric.water_evades));
    obj.set("pier_npc_avoided", std::max(0, metric.pier_npc_avoided));
    obj.set("turnarounds", std::max(0, metric.turnarounds));
    obj.set("cycles_completed", std::max(0, metric.cycles_completed));
    common::ProtocolEmitter([&ctx](std::string_view line) { ctx.emit_log(line); }).emit_metric_json(obj);
}

void HarvestToastOcr::emit_shore_collectible_metric(TaskContext& ctx,
                                                    std::string_view item_type,
                                                    std::string_view raw_text,
                                                    std::string_view session_id) {
    if (!ctx.log) return;
    const bool is_coral = (item_type == "coral");
    const std::string canonical = is_coral ? std::string("珊瑚枝") : std::string("贝壳");
    const std::string trimmed = common::trim_ascii(raw_text);
    const std::string effective_raw = trimmed.empty() ? canonical : trimmed;

    JsonValue obj = JsonValue::object();
    obj.set("phase", std::string("harvest_item"));
    obj.set("at_us", static_cast<double>(next_monotonic_harvest_us()));
    obj.set("mode", std::string("record"));
    obj.set("kind", std::string("shore"));
    obj.set("item_type", is_coral ? std::string("coral") : std::string("shell"));
    obj.set("species", canonical);
    obj.set("raw_text", effective_raw);
    obj.set("rarity", std::string("normal"));
    obj.set("is_radiant", false);
    obj.set("is_new", false);
    obj.set("source", std::string("pickup_tag"));
    if (!session_id.empty()) {
        obj.set("session_id", std::string(session_id));
    }
    common::ProtocolEmitter([&ctx](std::string_view line) { ctx.emit_log(line); }).emit_metric_json(obj);
    emit_pickup_metric(ctx, canonical, "shore", 1);
}

} // namespace petit
