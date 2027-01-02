#include "petit/neighbor_ext.hpp"

#include <algorithm>
#include <array>
#include <cmath>
#include <cstdint>
#include <map>
#include <optional>
#include <queue>
#include <set>
#include <string>
#include <string_view>
#include <utility>
#include <vector>

#include "petit/coastal_ai.hpp"
#include "petit/common/text/ascii_str.hpp"
#include "petit/json_lite.hpp"
#include "petit/perception/onnx/backpack_item_recognizer.hpp"
#include "../task_internal.hpp"
#include "routine_common.hpp"

namespace petit {
namespace {

// 对齐 PC l2/neighbors.py 与 l2/faces.py 的 1280x720 参考几何标定。
constexpr double kMarksLeft720 = 1280.0 - 392.0;   // 888
constexpr double kMarksRight720 = 1280.0 - 68.0;   // 1212
constexpr double kFirstRowOffset720 = 46.5;
constexpr double kRowPitch720 = 46.3;
constexpr double kRowFreeAboveHeading720 = 20.0;
constexpr int kInsideNear720 = 10;
constexpr int kInsideFar720 = 15;
constexpr int kOutsideNear720 = 22;
constexpr int kOutsideFar720 = 25;
constexpr double kMinMarkOff = 7.0;
constexpr int kItemMaxWidth720 = 46;
constexpr int kMinMarkWidth720 = 24;

constexpr double kFacePitch720 = 63.75;
constexpr double kFaceY720 = 40.0;
constexpr int kFaceStripLeft720 = 640 - 205 - 25;  // 410
constexpr int kFaceStripRight720 = 640 + 215 + 25; // 880
constexpr int kRingMinSize720 = 54;
constexpr int kRingMaxWidth720 = 66;

void sleep_pref_interruptible(TaskContext& ctx, double seconds) {
    if (!ctx.clock || seconds <= 0.0) return;
    double left = seconds;
    while (left > 0.0 && !ctx.should_stop()) {
        const double step = std::min(0.15, left);
        ctx.clock->sleep_s(step);
        left -= step;
    }
}

int pref_to_720_x(int px, const CoordMapper& mapper) noexcept {
    const double s = std::max(0.25, mapper.scale());
    return static_cast<int>(std::lround(static_cast<double>(px - mapper.safe_rect().x) / s));
}

int pref_to_720_y(int py, const CoordMapper& mapper) noexcept {
    const double s = std::max(0.25, mapper.scale());
    return static_cast<int>(std::lround(static_cast<double>(py - mapper.safe_rect().y) / s));
}

// 去除 ASCII 空白与常见标点符号，仅保留中文/字母数字以对齐 PC `text_key`。
std::string pref_text_key(std::string_view raw) {
    std::string out;
    out.reserve(raw.size());
    std::size_t i = 0;
    while (i < raw.size()) {
        const unsigned char c = static_cast<unsigned char>(raw[i]);
        if (c < 0x80u) {
            if ((c >= '0' && c <= '9') || (c >= 'A' && c <= 'Z') || (c >= 'a' && c <= 'z')) {
                out.push_back(static_cast<char>(c));
            }
            ++i;
            continue;
        }
        // 过滤常见 UTF-8 全角标点与空白（U+3000..U+303F、U+FF00..U+FFEF）。
        if ((c & 0xF0u) == 0xE0u && i + 2 < raw.size()) {
            const std::uint32_t cp =
                ((static_cast<std::uint32_t>(c & 0x0Fu)) << 12) |
                ((static_cast<std::uint32_t>(static_cast<unsigned char>(raw[i + 1]) & 0x3Fu)) << 6) |
                static_cast<std::uint32_t>(static_cast<unsigned char>(raw[i + 2]) & 0x3Fu);
            const bool is_punct = (cp >= 0x3000u && cp <= 0x303Fu) || (cp >= 0xFF00u && cp <= 0xFF60u);
            if (!is_punct) {
                out.append(raw.substr(i, 3));
            }
            i += 3;
            continue;
        }
        if ((c & 0xE0u) == 0xC0u && i + 1 < raw.size()) {
            out.append(raw.substr(i, 2));
            i += 2;
        } else if ((c & 0xF8u) == 0xF0u && i + 3 < raw.size()) {
            out.append(raw.substr(i, 4));
            i += 4;
        } else {
            ++i;
        }
    }
    return out;
}

std::string_view drop_first_utf8_codepoint(std::string_view s) noexcept {
    if (s.empty()) return {};
    const unsigned char c = static_cast<unsigned char>(s[0]);
    std::size_t step = 1;
    if ((c & 0xE0u) == 0xC0u) step = 2;
    else if ((c & 0xF0u) == 0xE0u) step = 3;
    else if ((c & 0xF8u) == 0xF0u) step = 4;
    return step < s.size() ? s.substr(step) : std::string_view{};
}

// 对齐 PC `says(text, word)`：允许前置星标图标被 OCR 误识为单个字符。
bool pref_says(std::string_view text, std::string_view word) {
    if (word.empty()) return false;
    const std::string key = pref_text_key(text);
    if (key == word) return true;
    return drop_first_utf8_codepoint(key) == word;
}

bool pref_same_name(std::string_view a, std::string_view b) {
    if (a.empty() || b.empty()) return false;
    const std::string ca = canonicalize_neighbor_name(a);
    const std::string cb = canonicalize_neighbor_name(b);
    if (!ca.empty() && ca == cb) return true;
    return pref_says(a, b) || pref_says(b, a);
}

double median_of(std::vector<double>& vals) {
    if (vals.empty()) return 0.0;
    const std::size_t mid = vals.size() / 2;
    std::nth_element(vals.begin(), vals.begin() + static_cast<std::ptrdiff_t>(mid), vals.end());
    if ((vals.size() & 1u) == 1u) return vals[mid];
    const double hi = vals[mid];
    const double lo = *std::max_element(vals.begin(), vals.begin() + static_cast<std::ptrdiff_t>(mid));
    return 0.5 * (lo + hi);
}

// 一维高斯平滑（sigma=25，边界复制），用于在无 OpenCV 依赖下估计每列背景基准色。
void gaussian_smooth_1d_rgb(const std::vector<std::array<double, 3>>& src,
                            std::vector<std::array<double, 3>>& dst,
                            double sigma = 25.0) {
    const int n = static_cast<int>(src.size());
    dst.assign(src.size(), {0.0, 0.0, 0.0});
    if (n <= 0) return;
    const int radius = std::min(n - 1, static_cast<int>(std::ceil(sigma * 2.5)));
    std::vector<double> kernel(static_cast<std::size_t>(2 * radius + 1), 0.0);
    double wsum = 0.0;
    const double inv2s2 = 1.0 / (2.0 * sigma * sigma);
    for (int k = -radius; k <= radius; ++k) {
        const double w = std::exp(-static_cast<double>(k * k) * inv2s2);
        kernel[static_cast<std::size_t>(k + radius)] = w;
        wsum += w;
    }
    for (double& w : kernel) w /= wsum;

    for (int i = 0; i < n; ++i) {
        std::array<double, 3> acc{0.0, 0.0, 0.0};
        for (int k = -radius; k <= radius; ++k) {
            const int idx = std::clamp(i + k, 0, n - 1);
            const double w = kernel[static_cast<std::size_t>(k + radius)];
            acc[0] += src[static_cast<std::size_t>(idx)][0] * w;
            acc[1] += src[static_cast<std::size_t>(idx)][1] * w;
            acc[2] += src[static_cast<std::size_t>(idx)][2] * w;
        }
        dst[static_cast<std::size_t>(i)] = acc;
    }
}

void morph_close_1d(std::vector<std::uint8_t>& mask, int ksize) {
    const int n = static_cast<int>(mask.size());
    if (n <= 0 || ksize <= 1) return;
    const int r = ksize / 2;
    std::vector<std::uint8_t> dilated(static_cast<std::size_t>(n), 0u);
    for (int i = 0; i < n; ++i) {
        std::uint8_t v = 0u;
        for (int k = std::max(0, i - r); k <= std::min(n - 1, i + r); ++k) {
            if (mask[static_cast<std::size_t>(k)] != 0u) {
                v = 1u;
                break;
            }
        }
        dilated[static_cast<std::size_t>(i)] = v;
    }
    for (int i = 0; i < n; ++i) {
        std::uint8_t v = 1u;
        for (int k = std::max(0, i - r); k <= std::min(n - 1, i + r); ++k) {
            if (dilated[static_cast<std::size_t>(k)] == 0u) {
                v = 0u;
                break;
            }
        }
        mask[static_cast<std::size_t>(i)] = v;
    }
}

void morph_open_1d(std::vector<std::uint8_t>& mask, int ksize) {
    const int n = static_cast<int>(mask.size());
    if (n <= 0 || ksize <= 1) return;
    const int r = ksize / 2;
    std::vector<std::uint8_t> eroded(static_cast<std::size_t>(n), 0u);
    for (int i = 0; i < n; ++i) {
        std::uint8_t v = 1u;
        for (int k = std::max(0, i - r); k <= std::min(n - 1, i + r); ++k) {
            if (mask[static_cast<std::size_t>(k)] == 0u) {
                v = 0u;
                break;
            }
        }
        eroded[static_cast<std::size_t>(i)] = v;
    }
    for (int i = 0; i < n; ++i) {
        std::uint8_t v = 0u;
        for (int k = std::max(0, i - r); k <= std::min(n - 1, i + r); ++k) {
            if (eroded[static_cast<std::size_t>(k)] != 0u) {
                v = 1u;
                break;
            }
        }
        mask[static_cast<std::size_t>(i)] = v;
    }
}

std::vector<NeighborPrefMark> detect_pref_row_marks_impl(const ImageView& frame_bgr,
                                                         const CoordMapper& mapper,
                                                         double row_y_720,
                                                         const std::vector<OcrHit>& panel_hits,
                                                         bool* out_unclear) {
    if (out_unclear != nullptr) *out_unclear = false;
    std::vector<NeighborPrefMark> result;
    if (frame_bgr.empty() || frame_bgr.channels() < 3) return result;

    const int left_720 = static_cast<int>(std::lround(kMarksLeft720));
    const int right_720 = static_cast<int>(std::lround(kMarksRight720));
    const int width_720 = right_720 - left_720;
    const int mid_y = static_cast<int>(std::lround(row_y_720));
    if (width_720 <= 0 || mid_y - kOutsideFar720 < 0 || mid_y + kOutsideFar720 >= 720) {
        return result;
    }

    const int ch = frame_bgr.channels();
    std::vector<std::array<double, 3>> inside_col(static_cast<std::size_t>(width_720), {0.0, 0.0, 0.0});
    std::vector<std::array<double, 3>> outside_col(static_cast<std::size_t>(width_720), {0.0, 0.0, 0.0});

    std::vector<double> sb, sg, sr;
    sb.reserve(24u);
    sg.reserve(24u);
    sr.reserve(24u);

    auto sample_band_col = [&](int x_720, int near_dy, int far_dy) -> std::array<double, 3> {
        sb.clear();
        sg.clear();
        sr.clear();
        const Point px_base = detail::map_pt_720(mapper, static_cast<double>(x_720), static_cast<double>(mid_y));
        const int px = std::clamp(px_base.x, 0, frame_bgr.width() - 1);
        for (int sign : {-1, 1}) {
            for (int dy = near_dy; dy <= far_dy; ++dy) {
                const Point p = detail::map_pt_720(mapper, static_cast<double>(x_720),
                                                   static_cast<double>(mid_y + sign * dy));
                const int py = std::clamp(p.y, 0, frame_bgr.height() - 1);
                const std::uint8_t* ptr = frame_bgr.row(py) + px * ch;
                sb.push_back(static_cast<double>(ptr[0]));
                sg.push_back(static_cast<double>(ptr[1]));
                sr.push_back(static_cast<double>(ptr[2]));
            }
        }
        return {median_of(sb), median_of(sg), median_of(sr)};
    };

    for (int col = 0; col < width_720; ++col) {
        const int x_720 = left_720 + col;
        inside_col[static_cast<std::size_t>(col)] = sample_band_col(x_720, kInsideNear720, kInsideFar720);
        outside_col[static_cast<std::size_t>(col)] = sample_band_col(x_720, kOutsideNear720, kOutsideFar720);
    }

    std::vector<std::array<double, 3>> ground;
    gaussian_smooth_1d_rgb(outside_col, ground, 25.0);

    std::vector<std::array<double, 3>> off(static_cast<std::size_t>(width_720), {0.0, 0.0, 0.0});
    std::vector<std::uint8_t> mask(static_cast<std::size_t>(width_720), 0u);
    for (int col = 0; col < width_720; ++col) {
        const std::size_t idx = static_cast<std::size_t>(col);
        off[idx][0] = inside_col[idx][0] - ground[idx][0];
        off[idx][1] = inside_col[idx][1] - ground[idx][1];
        off[idx][2] = inside_col[idx][2] - ground[idx][2];
        const double max_abs = std::max({std::abs(off[idx][0]), std::abs(off[idx][1]), std::abs(off[idx][2])});
        mask[idx] = (max_abs > kMinMarkOff) ? 1u : 0u;
    }

    morph_close_1d(mask, 5);
    morph_open_1d(mask, 9);

    int col = 0;
    while (col < width_720) {
        if (mask[static_cast<std::size_t>(col)] == 0u) {
            ++col;
            continue;
        }
        const int start = col;
        while (col < width_720 && mask[static_cast<std::size_t>(col)] != 0u) ++col;
        const int end = col;
        const int span = end - start;
        const bool cut = (start == 0 || end == width_720);
        if (cut || span < kMinMarkWidth720) {
            if (out_unclear != nullptr) *out_unclear = true;
            continue;
        }

        const int inner_start = std::min(end - 1, start + 3);
        const int inner_end = std::max(inner_start + 1, end - 3);
        sb.clear();
        sg.clear();
        sr.clear();
        for (int k = inner_start; k < inner_end; ++k) {
            sb.push_back(off[static_cast<std::size_t>(k)][0]);
            sg.push_back(off[static_cast<std::size_t>(k)][1]);
            sr.push_back(off[static_cast<std::size_t>(k)][2]);
        }
        const auto kind = classify_pref_mark_color(span, median_of(sb), median_of(sg), median_of(sr));
        if (!kind.has_value()) {
            if (out_unclear != nullptr) *out_unclear = true;
            continue;
        }

        const int mark_left_720 = left_720 + start;
        const int mark_right_720 = mark_left_720 + span;

        // 归并落在该标记范围内的 OCR 文本（按 X 升序拼接）。
        std::vector<std::pair<int, std::string>> inside_texts;
        for (const auto& h : panel_hits) {
            const int hx = pref_to_720_x(h.box.center().x, mapper);
            const int hy = pref_to_720_y(h.box.center().y, mapper);
            if (hx >= mark_left_720 - 4 && hx <= mark_right_720 + 4 && std::abs(hy - mid_y) <= kInsideFar720 + 2) {
                inside_texts.emplace_back(hx, h.text);
            }
        }
        std::sort(inside_texts.begin(), inside_texts.end(),
                  [](const auto& a, const auto& b) { return a.first < b.first; });
        std::string combined;
        for (const auto& kv : inside_texts) combined += kv.second;
        const std::string key = pref_text_key(combined);

        NeighborPrefMark mark{};
        mark.is_item = kind->first;
        mark.shown = kind->second;
        mark.left_720 = mark_left_720;
        mark.width_720 = span;

        if (!mark.is_item) {
            if (mark.shown) {
                mark.name = key;
            } else if (!key.empty()) {
                // 视觉像未解锁灰胶囊却读出了有效文字 -> 页面仍处于淡入过渡帧，标记不清拒绝误写。
                if (out_unclear != nullptr) *out_unclear = true;
                continue;
            }
        } else if (mark.shown) {
            // 圆形点名物品优先取 OCR（若有文字标注）；离线像素图标未识别时保持空串交由零猜测守卫留空。
            mark.name = key;
        }
        result.push_back(std::move(mark));
    }

    return result;
}

std::string extract_starbay_header_name(const std::vector<OcrHit>& header_hits, const CoordMapper& mapper) {
    if (header_hits.empty()) return {};
    std::vector<OcrHit> sorted = header_hits;
    std::sort(sorted.begin(), sorted.end(), [&mapper](const OcrHit& a, const OcrHit& b) {
        return pref_to_720_x(a.box.x, mapper) < pref_to_720_x(b.box.x, mapper);
    });
    std::string combined;
    for (const auto& h : sorted) combined += h.text;
    const std::string key = pref_text_key(combined);
    const std::size_t pos = key.find("星湾");
    if (pos == std::string::npos) return {};
    return canonicalize_neighbor_name(std::string_view(key).substr(pos + std::string_view("星湾").size()));
}

bool readings_equal_for_stability(const NeighborPrefReading& a, const NeighborPrefReading& b) {
    return a.clear && b.clear && pref_same_name(a.name, b.name) && a.found == b.found &&
           a.settled == b.settled && a.odd == b.odd && a.left_open == b.left_open;
}

void enrich_shown_item_marks_with_recognizer(TaskContext& ctx,
                                             const ImageView& frame_bgr,
                                             double row_y_720,
                                             std::vector<NeighborPrefMark>& marks,
                                             const NeighborPrefCatalogEntry& entry,
                                             const std::map<std::string, std::int64_t>& listed_items) {
    if (ctx.coastal_ai == nullptr || ctx.mapper == nullptr || frame_bgr.empty()) return;
    const auto* bp = ctx.coastal_ai->resolve_backpack_item_recognizer(ctx.resolver);
    if (bp == nullptr || !bp->ready() || bp->circuit_open()) return;

    std::vector<std::size_t> target_indices;
    std::vector<Rect> rois;
    for (std::size_t i = 0; i < marks.size(); ++i) {
        if (!marks[i].is_item || !marks[i].shown || !marks[i].name.empty()) continue;
        const double cx = static_cast<double>(marks[i].left_720) + static_cast<double>(marks[i].width_720) * 0.5;
        rois.push_back(detail::map_720(*ctx.mapper, cx - 22.0, row_y_720 - 22.0, 44.0, 44.0)
                           .clamped(frame_bgr.width(), frame_bgr.height()));
        target_indices.push_back(i);
    }
    if (rois.empty()) return;

    BackpackScanOptions opts{};
    opts.exclude_cards = true;
    opts.skip_empty_check = true;
    const auto preds = bp->scan_slots(frame_bgr, rois, opts);
    if (!preds.has_value() || preds->size() != target_indices.size()) return;
    const BackpackPrototypeBank* bank = bp->bank_ready() ? &bp->bank() : nullptr;

    (void)entry;
    for (std::size_t k = 0; k < target_indices.size(); ++k) {
        const auto& pred = (*preds)[k];
        if (!pred.is_high_confidence() || pred.canonical_name.empty()) continue;
        // 仅当高置信识别结果与该友邻目录中的点名物品一致（含别名匹配）时回填，严禁瞎猜。
        for (const auto& [item_name, _id] : listed_items) {
            if (pred.canonical_name == item_name ||
                (bank != nullptr && bank->names_match(pred.canonical_name, item_name))) {
                marks[target_indices[k]].name = item_name;
                break;
            }
        }
    }
}

struct PrefSectionSpec {
    const char* reaction = nullptr;
    double top_y = 0.0;
    double foot_y = 0.0;
    const std::map<std::string, std::int64_t>* items = nullptr;
    const std::vector<std::string>* tags = nullptr;
};

// 复用统一多行循环扫描 喜爱/好感/反感 三区段；当传入非空 ctx 时，同步用共享 L1 识别器补全
// 含点名物品（love / like / dislike）的每一行，避免单行覆盖整区或漏补 dislike 点名物品。
bool scan_neighbor_pref_sections(const ImageView& frame_bgr,
                                 const CoordMapper& mapper,
                                 const std::vector<OcrHit>& panel_hits,
                                 const NeighborPrefCatalogEntry& entry,
                                 double y_love,
                                 double y_like,
                                 double y_dislike,
                                 double bottom_y,
                                 TaskContext* enrich_ctx,
                                 std::map<std::string, std::map<std::string, bool>>& out_found,
                                 std::vector<std::string>& out_odd,
                                 int& out_left_open) {
    out_found.clear();
    out_odd.clear();
    out_left_open = 0;

    const std::array<PrefSectionSpec, 3> sections = {{
        {"love", y_love, y_like, &entry.love_items, &entry.love_tags},
        {"like", y_like, y_dislike, &entry.like_items, &entry.like_tags},
        {"dislike", y_dislike, bottom_y, &entry.dislike_items, &entry.dislike_tags},
    }};

    int found_total = 0;
    for (const auto& sec : sections) {
        std::vector<NeighborPrefMark> marks;
        double row_y = sec.top_y + kFirstRowOffset720;
        bool section_unclear = false;
        while (row_y < sec.foot_y - kRowFreeAboveHeading720) {
            bool row_unclear = false;
            auto row_marks = detect_pref_row_marks_impl(frame_bgr, mapper, row_y, panel_hits, &row_unclear);
            if (row_unclear) {
                section_unclear = true;
                break;
            }
            if (row_marks.empty()) break;
            if (enrich_ctx != nullptr && !sec.items->empty()) {
                enrich_shown_item_marks_with_recognizer(*enrich_ctx, frame_bgr, row_y, row_marks, entry, *sec.items);
            }
            for (auto& m : row_marks) marks.push_back(std::move(m));
            row_y += kRowPitch720;
        }
        if (section_unclear || marks.empty()) {
            out_found.clear();
            out_odd.clear();
            return false;
        }
        auto diff = resolve_pref_section_found_out(marks, *sec.items, *sec.tags);
        if (!diff.found.empty()) {
            found_total += static_cast<int>(diff.found.size());
            out_found[sec.reaction] = std::move(diff.found);
        }
        for (auto& o : diff.odd) out_odd.push_back(std::move(o));
    }

    const int listed_total =
        static_cast<int>(entry.love_items.size() + entry.love_tags.size() + entry.like_items.size() +
                         entry.like_tags.size() + entry.dislike_items.size() + entry.dislike_tags.size());
    out_left_open = std::max(0, listed_total - found_total);
    return true;
}

} // namespace

NeighborPrefScanConfig NeighborPrefScanConfig::from_json(std::string_view json) {
    NeighborPrefScanConfig cfg{};
    const auto parsed = parse_json(json);
    if (!parsed.ok() || !parsed.value.is_object()) return cfg;
    const auto& obj = parsed.value;
    if (const auto* v = obj.find("max_neighbors"); v != nullptr && v->is_number()) {
        cfg.max_neighbors = std::clamp(v->as_int(16), 1, 32);
    }
    if (const auto* v = obj.find("timeout_s"); v != nullptr && v->is_number()) {
        cfg.timeout_s = std::clamp(v->as_double(120.0), 20.0, 300.0);
    }
    if (const auto* v = obj.find("auto_open_starbay"); v != nullptr && v->is_bool()) {
        cfg.auto_open_starbay = v->as_bool(true);
    }
    if (const auto* v = obj.find("close_after_scan"); v != nullptr && v->is_bool()) {
        cfg.close_after_scan = v->as_bool(true);
    }
    return cfg;
}

const std::vector<NeighborPrefCatalogEntry>& builtin_neighbor_pref_catalog() {
    // 与 app/src/main/assets/data/neighbors.json 严格一致的 10 位星湾友邻图鉴条目（ID、点名物品 itemId、标签名）。
    static const std::vector<NeighborPrefCatalogEntry> kCatalog = {
        {
            "manna",
            "蛮蛮",
            {{"桃林侠风木人桩", 2235}, {"桃林侠风梅花桩", 2236}, {"专业放映机", 2532}},
            {},
            {},
            {"黑色", "白色", "含水果", "拖鞋"},
            {{"浅黄循环回收箱", 1637}},
            {"辣椒"},
        },
        {
            "medowlyn",
            "绵朵莉",
            {{"杂草", 50000}, {"眠月睡袍", 1160515}, {"云朵小饼干", 2010322}, {"毛绒天空玩偶", 1861}},
            {},
            {},
            {"玩偶", "蓝色", "白色", "连衣裙", "含番茄", "鲜花"},
            {},
            {"金属", "海岸生物", "含海鲜"},
        },
        {
            "rebella",
            "热贝尔",
            {{"流金石", 30131}, {"轰炸大菇肉", 2010058}},
            {},
            {},
            {"绿色", "石制", "青色", "荤菜", "冰箱"},
            {},
            {"素菜", "古典", "塑料"},
        },
        {
            "isaki",
            "伊佐奇",
            {{"独角仙", 44052}, {"野趣犬屋", 1413}, {"黄金大兜丸雕像", 1599}, {"独角仙米面包", 2010057}},
            {},
            {},
            {"甲虫", "黄色", "街道装饰", "运动", "木制"},
            {},
            {"水生生物", "古典"},
        },
        {
            "yunguo",
            "云果",
            {{"外婆菜饭", 2010062}, {"竹香苹果冰", 2010056}, {"苹果", 30161}, {"竹子", 30109}},
            {},
            {},
            {"农牧装饰", "绿色", "红色", "肥料", "竹制", "神秘菜肴"},
            {},
            {"黑色", "塑料"},
        },
        {
            "dorjelang",
            "多杰朗",
            {{"冬虫夏草煲", 2010059}, {"牧流云制帽箱", 1629}},
            {},
            {},
            {"红色", "橙色", "浪漫", "藤草", "含海鲜", "烧烤", "头部饰品"},
            {},
            {"甲虫", "金属"},
        },
        {
            "msafiri",
            "萨飞里",
            {{"拾穗麦草垛", 1584}, {"黄花仙人球盆栽", 1528}, {"手作虎斑猫玩偶", 1666},
             {"骄阳橙运动鞋", 1160371}, {"落日原风滚草", 2121}},
            {},
            {},
            {"烧烤", "棕色", "藤草"},
            {{"果蔬沙拉", 2010033}},
            {"浴缸", "饮品"},
        },
        {
            "harpeno",
            "哈佩诺",
            {{"泊光启航氛围灯", 2129}, {"卡拉红汁炖肉", 2010068}, {"泊光充能书柜", 2128}, {"有电充电桩", 1829}},
            {},
            {},
            {"彩色", "炖菜", "木制", "眼镜"},
            {{"笔记本电脑", 1162}},
            {"玻璃"},
        },
        {
            "tika",
            "缇卡",
            {{"牛油果", 30265}, {"时尚黑猫眼墨镜", 1160575}, {"百果甜甜圈", 2010323}, {"果果乐实验箱", 2244}},
            {},
            {},
            {"毛线", "木制", "绿色", "树生水果", "农牧装饰", "含水果"},
            {{"杂草", 50000}},
            {"学术用品"},
        },
        {
            "heyu",
            "鹤玉",
            {{"鹤长生书法组", 2417}, {"地三鲜", 2010075}, {"得闲茶炉", 2289}, {"迎客松种子", 50367}},
            {},
            {},
            {"白色", "黑色", "甜点", "浴缸", "水景"},
            {},
            {"荤菜"},
        },
    };
    return kCatalog;
}

std::optional<NeighborPrefCatalogEntry> lookup_neighbor_pref_catalog(std::string_view name_or_id) {
    if (name_or_id.empty()) return std::nullopt;
    const std::string low = common::to_lower_ascii(common::trim_ascii(name_or_id));
    const std::string canonical = canonicalize_neighbor_name(name_or_id);
    const std::string by_id = neighbor_id_to_name(low);
    for (const auto& entry : builtin_neighbor_pref_catalog()) {
        if (entry.id == low || entry.name == canonical || (!by_id.empty() && entry.name == by_id)) {
            return entry;
        }
    }
    return std::nullopt;
}

std::string neighbor_pref_gift_key(const std::map<std::string, std::int64_t>& items, std::string_view name) {
    if (const auto it = items.find(std::string(name)); it != items.end()) {
        return std::to_string(it->second);
    }
    if (name == "肥料袋" || name == "#肥料袋") {
        return "#肥料";
    }
    return "#" + std::string(name);
}

std::optional<std::pair<bool, bool>> classify_pref_mark_color(int width_720,
                                                              double off_b,
                                                              double off_g,
                                                              double off_r) noexcept {
    const bool is_item = (width_720 <= kItemMaxWidth720);
    if (off_r - off_b >= 24.0 && off_b < 3.0) {
        return is_item ? std::optional<std::pair<bool, bool>>({true, true}) : std::nullopt;
    }
    if (off_g >= 40.0 && off_b >= 30.0) {
        return is_item ? std::nullopt : std::optional<std::pair<bool, bool>>({false, true});
    }
    if (off_g >= 8.0 && off_g <= 24.0 && off_b <= off_g + 3.0 && off_r <= off_g) {
        return std::make_pair(is_item, false);
    }
    return std::nullopt;
}

std::vector<NeighborPrefMark> detect_pref_row_marks(const ImageView& frame_bgr,
                                                    const CoordMapper& mapper,
                                                    double row_y_720,
                                                    const std::vector<OcrHit>& panel_hits) {
    return detect_pref_row_marks_impl(frame_bgr, mapper, row_y_720, panel_hits, nullptr);
}

std::string normalize_pref_tag_name(std::string_view raw) {
    // PR #1952：云果旧标签「肥料袋」统一归一到「肥料」，同时兼容旧截图/旧词表字串输入。
    if (raw == "肥料袋") {
        return "肥料";
    }
    if (raw == "#肥料袋") {
        return "#肥料";
    }
    return std::string(raw);
}

NeighborPrefSectionDiff resolve_pref_section_found_out(
    const std::vector<NeighborPrefMark>& marks,
    const std::map<std::string, std::int64_t>& listed_items,
    const std::vector<std::string>& listed_tags) {
    NeighborPrefSectionDiff out{};

    auto process_kind = [&](bool is_item, const std::set<std::string>& listed_names) {
        std::vector<const NeighborPrefMark*> own;
        std::vector<std::string> shown_names;
        for (const auto& m : marks) {
            if (m.is_item != is_item) continue;
            own.push_back(&m);
            if (m.shown) {
                shown_names.push_back(is_item ? m.name : normalize_pref_tag_name(m.name));
            }
        }
        std::set<std::string> right;
        for (const std::string& name : shown_names) {
            if (listed_names.count(name) > 0) {
                right.insert(name);
            } else {
                out.odd.push_back(name);
            }
        }
        for (const std::string& name : right) {
            out.found[neighbor_pref_gift_key(listed_items, name)] = true;
        }
        // 零猜测原则（对齐 PC l3/neighbors.py::found_out）：
        // 仅当页面上此类标记数量与目录条目数完全相等，且所有已显示项都准确命中目录时，
        // 才能确定其余问号格必为未解锁（false）；否则宁可留空也不覆写已有记录。
        if (own.size() == listed_names.size() && right.size() == shown_names.size()) {
            for (const std::string& name : listed_names) {
                if (right.count(name) == 0) {
                    out.found[neighbor_pref_gift_key(listed_items, name)] = false;
                }
            }
        }
    };

    std::set<std::string> item_names;
    for (const auto& kv : listed_items) item_names.insert(kv.first);
    std::set<std::string> tag_names;
    for (const auto& tag : listed_tags) tag_names.insert(normalize_pref_tag_name(tag));

    process_kind(true, item_names);
    process_kind(false, tag_names);
    return out;
}

std::optional<int> detect_starbay_selected_face_ring_x(const ImageView& frame_bgr,
                                                       const CoordMapper& mapper) noexcept {
    if (frame_bgr.empty() || frame_bgr.channels() < 3) return std::nullopt;
    const int w_720 = kFaceStripRight720 - kFaceStripLeft720;
    const int h_720 = static_cast<int>(kFaceY720) + 70;
    if (w_720 <= 0 || h_720 <= 0) return std::nullopt;

    const int ch = frame_bgr.channels();
    std::vector<std::uint8_t> yellow(static_cast<std::size_t>(w_720 * h_720), 0u);
    for (int y = 0; y < h_720; ++y) {
        for (int x = 0; x < w_720; ++x) {
            const Point p = detail::map_pt_720(mapper, static_cast<double>(kFaceStripLeft720 + x),
                                               static_cast<double>(y));
            if (p.x < 0 || p.x >= frame_bgr.width() || p.y < 0 || p.y >= frame_bgr.height()) continue;
            const std::uint8_t* ptr = frame_bgr.row(p.y) + p.x * ch;
            const int b = ptr[0];
            const int g = ptr[1];
            const int r = ptr[2];
            if (r > 200 && g > 165 && g < 235 && b < 140 && (r - b) > 95) {
                yellow[static_cast<std::size_t>(y * w_720 + x)] = 1u;
            }
        }
    }

    std::vector<std::uint8_t> visited(yellow.size(), 0u);
    std::queue<int> q;
    for (int y = 0; y < h_720; ++y) {
        for (int x = 0; x < w_720; ++x) {
            const int idx = y * w_720 + x;
            if (yellow[static_cast<std::size_t>(idx)] == 0u || visited[static_cast<std::size_t>(idx)] != 0u) {
                continue;
            }
            visited[static_cast<std::size_t>(idx)] = 1u;
            q.push(idx);
            int min_x = x, max_x = x, min_y = y, max_y = y;
            while (!q.empty()) {
                const int cur = q.front();
                q.pop();
                const int cx = cur % w_720;
                const int cy = cur / w_720;
                min_x = std::min(min_x, cx);
                max_x = std::max(max_x, cx);
                min_y = std::min(min_y, cy);
                max_y = std::max(max_y, cy);
                for (int dy = -1; dy <= 1; ++dy) {
                    for (int dx = -1; dx <= 1; ++dx) {
                        if (dx == 0 && dy == 0) continue;
                        const int nx = cx + dx;
                        const int ny = cy + dy;
                        if (nx < 0 || nx >= w_720 || ny < 0 || ny >= h_720) continue;
                        const int nidx = ny * w_720 + nx;
                        if (yellow[static_cast<std::size_t>(nidx)] != 0u &&
                            visited[static_cast<std::size_t>(nidx)] == 0u) {
                            visited[static_cast<std::size_t>(nidx)] = 1u;
                            q.push(nidx);
                        }
                    }
                }
            }
            const int bw = max_x - min_x + 1;
            const int bh = max_y - min_y + 1;
            if (bw >= kRingMinSize720 && bh >= kRingMinSize720 &&
                std::abs((min_y + 30) - static_cast<int>(kFaceY720)) <= 10) {
                const int offset = (bw <= kRingMaxWidth720) ? (bw / 2) : 30;
                return kFaceStripLeft720 + min_x + offset;
            }
        }
    }
    return std::nullopt;
}

NeighborPrefReading parse_neighbor_profile_page(std::string_view header_name,
                                                const ImageView& frame_bgr,
                                                const CoordMapper& mapper,
                                                const std::vector<OcrHit>& panel_hits,
                                                const std::vector<OcrHit>& menu_hits,
                                                const std::vector<OcrHit>& status_hits) {
    NeighborPrefReading reading{};
    reading.name = canonicalize_neighbor_name(header_name);

    // 1. 定位 喜爱 / 好感 / 反感 与下方 关于 标题行 Y 坐标。
    std::optional<double> y_love;
    std::optional<double> y_like;
    std::optional<double> y_dislike;
    std::optional<double> y_below;
    for (const auto& h : panel_hits) {
        const double cy = static_cast<double>(pref_to_720_y(h.box.center().y, mapper));
        if (!y_love.has_value() && pref_says(h.text, "喜爱")) y_love = cy;
        else if (!y_like.has_value() && pref_says(h.text, "好感")) y_like = cy;
        else if (!y_dislike.has_value() && pref_says(h.text, "反感")) y_dislike = cy;
        else if (!y_below.has_value() && pref_says(h.text, "关于")) y_below = cy;
    }

    if (!y_love.has_value() || !y_like.has_value() || !y_dislike.has_value()) {
        reading.clear = false;
        return reading;
    }

    // 2. 校验面板顶部大字友邻名与左上角标题一致，防切人滑入延迟错配。
    std::string panel_name;
    int max_name_h = -1;
    for (const auto& h : panel_hits) {
        const double cy = static_cast<double>(pref_to_720_y(h.box.center().y, mapper));
        if (cy < *y_love - 40.0 && h.box.h > max_name_h) {
            const std::string k = pref_text_key(h.text);
            if (!k.empty()) {
                max_name_h = h.box.h;
                panel_name = canonicalize_neighbor_name(k);
            }
        }
    }
    if (!reading.name.empty() && !panel_name.empty() && !pref_same_name(reading.name, panel_name)) {
        reading.clear = false;
        return reading;
    }
    if (reading.name.empty()) {
        reading.name = panel_name;
    }

    // 3. 检测入住状态（左栏「交换日记」= 已入住；底部「正在星海旅行」= 未入住）。
    for (const auto& h : menu_hits) {
        if (h.text.find("交换日记") != std::string::npos) {
            reading.settled = true;
            break;
        }
    }
    if (!reading.settled.has_value()) {
        for (const auto& h : status_hits) {
            if (h.text.find("正在星海旅行") != std::string::npos || h.text.find("星海旅行") != std::string::npos) {
                reading.settled = false;
                break;
            }
        }
    }

    const auto entry_opt = lookup_neighbor_pref_catalog(reading.name);
    if (!entry_opt.has_value()) {
        reading.clear = true;
        return reading;
    }
    const NeighborPrefCatalogEntry& entry = *entry_opt;
    reading.name = entry.name;
    reading.neighbor_id = entry.id;

    // 4. 逐区段扫描视觉标记行并归并。
    const double bottom_y = y_below.value_or(720.0);
    if (!scan_neighbor_pref_sections(frame_bgr, mapper, panel_hits, entry, *y_love, *y_like, *y_dislike, bottom_y,
                                     nullptr, reading.found, reading.odd, reading.left_open)) {
        reading.clear = false;
        return reading;
    }
    reading.clear = true;
    return reading;
}

JsonValue build_neighbor_pref_scan_event_json(const NeighborPrefScanResult& result) {
    JsonValue results_obj = JsonValue::object();
    JsonValue settled_obj = JsonValue::object();
    JsonValue readings_arr = JsonValue::array();

    for (const auto& r : result.readings) {
        if (!r.neighbor_id.empty()) {
            if (!r.found.empty()) {
                JsonValue by_reaction = JsonValue::object();
                for (const auto& [reaction, kv] : r.found) {
                    JsonValue entries = JsonValue::object();
                    for (const auto& [gift_key, unlocked] : kv) {
                        entries.set(gift_key, unlocked);
                    }
                    by_reaction.set(reaction, std::move(entries));
                }
                results_obj.set(r.neighbor_id, std::move(by_reaction));
            }
            if (r.settled.has_value()) {
                settled_obj.set(r.neighbor_id, *r.settled);
            }
        }
        JsonValue item = JsonValue::object();
        item.set("neighbor_id", r.neighbor_id);
        item.set("name", r.name);
        item.set("clear", r.clear);
        item.set("left_open", r.left_open);
        if (r.settled.has_value()) {
            item.set("settled", *r.settled);
        } else {
            item.set("settled", nullptr);
        }
        JsonValue odd_arr = JsonValue::array();
        for (const auto& o : r.odd) odd_arr.push_back(o);
        item.set("odd", std::move(odd_arr));
        readings_arr.push_back(std::move(item));
    }

    JsonValue not_seen_arr = JsonValue::array();
    for (const auto& ns : result.not_seen) not_seen_arr.push_back(ns);

    JsonValue obj = JsonValue::object();
    obj.set("phase", std::string(kNeighborPrefScanPhase));
    obj.set("event", std::string(kNeighborPrefScanPhase));
    obj.set("task", "PetitNeighborPreferenceScan");
    obj.set("schema_version", kNeighborPrefScanSchemaVersion);
    obj.set("complete_coverage", result.complete_coverage);
    obj.set("neighbors_scanned", result.neighbors_scanned);
    obj.set("neighbors_unclear", result.neighbors_unclear);
    obj.set("not_seen", std::move(not_seen_arr));
    obj.set("results", std::move(results_obj));
    obj.set("settled", std::move(settled_obj));
    obj.set("readings", std::move(readings_arr));
    return obj;
}

void emit_neighbor_pref_scan_event(TaskContext& ctx, const NeighborPrefScanResult& result) {
    detail::emit_metric_json(ctx, build_neighbor_pref_scan_event_json(result));
}

NeighborPrefScanResult run_neighbor_pref_scan(TaskContext& ctx, const NeighborPrefScanConfig& cfg) {
    NeighborPrefScanResult res{};
    if (ctx.should_stop()) {
        res.ok = false;
        res.message = "友邻喜好扫描已手动停止";
        return res;
    }
    if (!ctx.frames || !ctx.touch || !ctx.clock || !ctx.mapper || !ctx.ocr) {
        res.ok = false;
        res.message = "友邻喜好扫描缺少必要运行时句柄（截图/触控/OCR）";
        detail::emit_warn(ctx, res.message);
        return res;
    }

    const double deadline = ctx.clock->now_s() + cfg.timeout_s;
    const Rect header_roi = detail::map_720(*ctx.mapper, 40.0, 16.0, 320.0, 56.0);
    const Rect menu_roi = detail::map_720(*ctx.mapper, 10.0, 110.0, 300.0, 360.0);
    const Rect panel_roi = detail::map_720(*ctx.mapper, 820.0, 60.0, 460.0, 600.0);
    const Rect status_roi = detail::map_720(*ctx.mapper, 400.0, 570.0, 480.0, 90.0);
    const Rect top_hud_roi = detail::map_720(*ctx.mapper, 740.0, 20.0, 535.0, 95.0);

    bool opened_starbay = false;
    auto on_starbay_page = [&](const ImageView& fv, std::string& out_header_name) -> bool {
        const auto h_hits = detail::ocr_roi(ctx, fv, header_roi);
        if (!are_neighbor_ocr_hits_payment_safe(h_hits)) return false;
        out_header_name = extract_starbay_header_name(h_hits, *ctx.mapper);
        return !out_header_name.empty() || detail::find_ocr_any(h_hits, {"星湾"}).has_value();
    };

    // 1. 确认或打开「星湾」页面。
    bool in_starbay = false;
    for (int attempt = 0; attempt < 6 && !ctx.should_stop() && ctx.clock->now_s() < deadline; ++attempt) {
        auto cap = ctx.frames->capture();
        if (!cap.ok() || cap.value.empty()) break;
        const ImageView fv = cap.value.view();
        std::string hname;
        if (on_starbay_page(fv, hname)) {
            in_starbay = true;
            break;
        }
        if (!cfg.auto_open_starbay) break;

        const auto hud_hits = detail::ocr_roi(ctx, fv, top_hud_roi);
        if (!are_neighbor_ocr_hits_payment_safe(hud_hits)) {
            res.ok = false;
            res.message = "检测到付费/星钻风险弹窗，已中止友邻喜好扫描";
            return res;
        }
        if (auto sb = detail::find_ocr_any(hud_hits, {"星湾"}); sb.has_value()) {
            opened_starbay = true;
            (void)ctx.touch->click(sb->box.center().x, sb->box.center().y);
            sleep_pref_interruptible(ctx, 1.00);
            continue;
        }
        // 兜底尝试点击右上角星湾位置。
        if (attempt == 1 && detail::is_main_world_hud(ctx, fv)) {
            opened_starbay = true;
            const Point sb_fb = detail::map_pt_720(*ctx.mapper, 1085.0, 58.0);
            (void)ctx.touch->click(sb_fb.x, sb_fb.y);
            sleep_pref_interruptible(ctx, 1.00);
            continue;
        }
        sleep_pref_interruptible(ctx, 0.45);
    }

    if (!in_starbay) {
        res.ok = false;
        res.message = "未能打开星湾界面，请在主世界或星湾资料页重试";
        detail::emit_warn(ctx, res.message);
        return res;
    }

    // 2. 切换至左侧「资料」页签。
    for (int tries = 0; tries < 6 && !ctx.should_stop() && ctx.clock->now_s() < deadline; ++tries) {
        auto cap = ctx.frames->capture();
        if (!cap.ok() || cap.value.empty()) break;
        const ImageView fv = cap.value.view();
        const auto p_hits = detail::ocr_roi(ctx, fv, panel_roi);
        if (detail::find_ocr_any(p_hits, {"喜爱"}).has_value() &&
            detail::find_ocr_any(p_hits, {"反感"}).has_value()) {
            break;
        }
        const auto m_hits = detail::ocr_roi(ctx, fv, menu_roi);
        if (!are_neighbor_ocr_hits_payment_safe(m_hits)) {
            res.ok = false;
            res.message = "检测到付费/星钻风险提示，已安全退出扫描";
            return res;
        }
        if (auto tab = detail::find_ocr_any(m_hits, {"资料"}); tab.has_value()) {
            (void)ctx.touch->click(tab->box.center().x, tab->box.center().y);
            sleep_pref_interruptible(ctx, 0.65);
            continue;
        }
        sleep_pref_interruptible(ctx, 0.35);
    }

    // 3. 逐个读取顶部头像栏友邻的稳定资料页（最多两次连续读数一致才确认，防滑入残影）。
    auto read_stable_profile = [&](std::string_view prev_name) -> std::optional<NeighborPrefReading> {
        std::optional<NeighborPrefReading> last;
        for (int look = 0; look < 10 && !ctx.should_stop() && ctx.clock->now_s() < deadline; ++look) {
            auto cap = ctx.frames->capture();
            if (!cap.ok() || cap.value.empty()) break;
            const ImageView fv = cap.value.view();
            const auto h_hits = detail::ocr_roi(ctx, fv, header_roi);
            const auto p_hits = detail::ocr_roi(ctx, fv, panel_roi);
            const auto m_hits = detail::ocr_roi(ctx, fv, menu_roi);
            const auto s_hits = detail::ocr_roi(ctx, fv, status_roi);
            if (!are_neighbor_ocr_hits_payment_safe(p_hits) || !are_neighbor_ocr_hits_payment_safe(m_hits)) {
                return std::nullopt;
            }
            const std::string hname = extract_starbay_header_name(h_hits, *ctx.mapper);
            NeighborPrefReading cur = parse_neighbor_profile_page(hname, fv, *ctx.mapper, p_hits, m_hits, s_hits);
            if (!prev_name.empty() && pref_same_name(cur.name, prev_name)) {
                last.reset();
                sleep_pref_interruptible(ctx, 0.20);
                continue;
            }
            // 若命中内置目录且存在已解锁但未认准的点名物品，尝试使用共享 L1 模型安全补全。
            if (cur.clear && !cur.neighbor_id.empty()) {
                if (const auto cat = lookup_neighbor_pref_catalog(cur.neighbor_id); cat.has_value()) {
                    // 仅当有空 odd（未认准圆形物品图标）时尝试补全；不增加无谓推理。
                    bool has_unidentified_icon = false;
                    for (const auto& o : cur.odd) {
                        if (o.empty()) {
                            has_unidentified_icon = true;
                            break;
                        }
                    }
                    if (has_unidentified_icon) {
                        std::optional<double> y_love, y_like, y_dislike, y_below;
                        for (const auto& h : p_hits) {
                            const double cy = static_cast<double>(pref_to_720_y(h.box.center().y, *ctx.mapper));
                            if (!y_love && pref_says(h.text, "喜爱")) y_love = cy;
                            else if (!y_like && pref_says(h.text, "好感")) y_like = cy;
                            else if (!y_dislike && pref_says(h.text, "反感")) y_dislike = cy;
                            else if (!y_below && pref_says(h.text, "关于")) y_below = cy;
                        }
                        if (y_love && y_like && y_dislike) {
                            std::map<std::string, std::map<std::string, bool>> enriched_found;
                            std::vector<std::string> enriched_odd;
                            int enriched_left_open = cur.left_open;
                            if (scan_neighbor_pref_sections(fv, *ctx.mapper, p_hits, *cat, *y_love, *y_like,
                                                            *y_dislike, y_below.value_or(720.0), &ctx, enriched_found,
                                                            enriched_odd, enriched_left_open)) {
                                cur.found = std::move(enriched_found);
                                cur.odd = std::move(enriched_odd);
                                cur.left_open = enriched_left_open;
                            }
                        }
                    }
                }
            }
            if (last.has_value() && readings_equal_for_stability(*last, cur)) {
                return cur;
            }
            last = std::move(cur);
            sleep_pref_interruptible(ctx, 0.22);
        }
        return last;
    };

    std::set<std::string> seen_names;
    std::string prev_name;
    int drag_attempts = 0;

    for (int step = 0; step < cfg.max_neighbors && !ctx.should_stop() && ctx.clock->now_s() < deadline; ++step) {
        auto reading_opt = read_stable_profile(prev_name);
        if (!reading_opt.has_value() || reading_opt->name.empty()) {
            break;
        }
        NeighborPrefReading r = std::move(*reading_opt);
        if (!seen_names.insert(r.name).second) {
            break;
        }
        prev_name = r.name;
        if (r.clear) {
            ++res.neighbors_scanned;
        } else {
            ++res.neighbors_unclear;
        }
        detail::emit_info(ctx, "友邻喜好扫描：已读取「" + r.name + "」（" + (r.clear ? "清晰" : "未读清") + "）");
        res.readings.push_back(std::move(r));

        // 检测已扫描完全部内置友邻即早停。
        bool all_known_seen = true;
        for (const auto& entry : builtin_neighbor_pref_catalog()) {
            if (seen_names.count(entry.name) == 0) {
                all_known_seen = false;
                break;
            }
        }
        if (all_known_seen) {
            break;
        }

        // 切到右侧下一位友邻头像，或在最右侧时左拖头像栏翻页。
        auto cap = ctx.frames->capture();
        if (!cap.ok() || cap.value.empty()) break;
        const auto ring_x = detect_starbay_selected_face_ring_x(cap.value.view(), *ctx.mapper);
        if (ring_x.has_value() && static_cast<double>(*ring_x) + kFacePitch720 <= 640.0 + 180.0) {
            const Point next_face =
                detail::map_pt_720(*ctx.mapper, static_cast<double>(*ring_x) + kFacePitch720, kFaceY720);
            (void)ctx.touch->click(next_face.x, next_face.y);
            sleep_pref_interruptible(ctx, 0.55);
            continue;
        }
        if (drag_attempts >= 4) break;
        ++drag_attempts;
        const Point drag_from = detail::map_pt_720(*ctx.mapper, 640.0 + 140.0, kFaceY720);
        const Point drag_to = detail::map_pt_720(*ctx.mapper, 640.0 - 140.0, kFaceY720);
        (void)ctx.touch->swipe(drag_from.x, drag_from.y, drag_to.x, drag_to.y, 450);
        sleep_pref_interruptible(ctx, 0.60);
        auto after_drag = ctx.frames->capture();
        if (after_drag.ok() && !after_drag.value.empty()) {
            if (const auto new_ring = detect_starbay_selected_face_ring_x(after_drag.value.view(), *ctx.mapper);
                new_ring.has_value() && static_cast<double>(*new_ring) + kFacePitch720 <= 640.0 + 180.0) {
                const Point next_face =
                    detail::map_pt_720(*ctx.mapper, static_cast<double>(*new_ring) + kFacePitch720, kFaceY720);
                (void)ctx.touch->click(next_face.x, next_face.y);
                sleep_pref_interruptible(ctx, 0.55);
            }
        }
    }

    // 计算未覆盖友邻清单。
    for (const auto& entry : builtin_neighbor_pref_catalog()) {
        if (seen_names.count(entry.name) == 0) {
            res.not_seen.push_back(entry.name);
        }
    }
    res.complete_coverage = res.not_seen.empty() && res.neighbors_unclear == 0;

    // 按需关闭星湾回到大世界。
    if (cfg.close_after_scan && opened_starbay && !ctx.should_stop()) {
        if (auto ec = ctx.frames->capture(); ec.ok() && !ec.value.empty()) {
            routine::click_close_x_or_fallback(ctx, ec.value.view());
            sleep_pref_interruptible(ctx, 0.55);
        }
    }

    emit_neighbor_pref_scan_event(ctx, res);

    if (ctx.should_stop()) {
        res.ok = false;
        res.message = "友邻喜好扫描已手动停止（已扫描 " + std::to_string(res.neighbors_scanned) + " 位）";
        return res;
    }
    res.ok = res.neighbors_scanned > 0;
    res.message = "友邻喜好扫描完成：清晰读取 " + std::to_string(res.neighbors_scanned) + " 位" +
                  (res.neighbors_unclear > 0 ? ("，未读清 " + std::to_string(res.neighbors_unclear) + " 位") : "") +
                  (!res.not_seen.empty() ? ("，未见 " + std::to_string(res.not_seen.size()) + " 位") : "");
    detail::emit_info(ctx, res.message);
    return res;
}

} // namespace petit
