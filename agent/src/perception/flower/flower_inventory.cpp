#include "petit/flower_vision.hpp"
#include "flower_internal.hpp"

#include <algorithm>
#include <array>
#include <cmath>
#include <cstddef>
#include <cstdint>
#include <cstring>
#include <fstream>
#include <iterator>
#include <limits>
#include <string>
#include <system_error>
#include <tuple>
#include <utility>
#include <vector>

#include "petit/json_lite.hpp"
#include "petit/perception/onnx/ep_policy.hpp"

namespace petit {

namespace {

using flower_detail::in_range_bgr;
using flower_detail::load_npy_bgr24;
using flower_detail::load_npy_file;
using flower_detail::load_npy_gray8;
using flower_detail::mask_mean_u8;
using flower_detail::sorted_component_rects;

constexpr Rect kFlowerTabRoi{25, 536, 495 - 25, 610 - 536};
constexpr Rect kRaisedPlantRoi{410, 180, 1100 - 410, 472 - 180};

double linear_quantile_u8(std::vector<std::uint8_t>& values, double q) {
    if (values.empty()) return 0.0;
    std::sort(values.begin(), values.end());
    if (values.size() == 1) return static_cast<double>(values[0]);
    const double pos = std::clamp(q, 0.0, 1.0) * static_cast<double>(values.size() - 1);
    const std::size_t lo = static_cast<std::size_t>(std::floor(pos));
    const std::size_t hi = std::min(values.size() - 1, lo + 1);
    const double frac = pos - static_cast<double>(lo);
    return static_cast<double>(values[lo]) * (1.0 - frac) + static_cast<double>(values[hi]) * frac;
}

// 菜单下划线与选中圆盘在切换过渡时会淡化，用通道差区分淡黄色与明亮雪地/草地（#1508）。
Image tab_yellow_mask(const ImageView& area) {
    if (area.empty() || area.channels() < 3) return {};
    Image mask(area.width(), area.height(), PixelFormat::Gray8, 0);
    const int ch = area.channels();
    for (int y = 0; y < area.height(); ++y) {
        const std::uint8_t* row = area.row(y);
        std::uint8_t* dst = mask.row(y);
        for (int x = 0; x < area.width(); ++x) {
            const std::uint8_t b = row[x * ch + 0];
            const std::uint8_t g = row[x * ch + 1];
            const std::uint8_t r = row[x * ch + 2];
            if (b >= 50 && b <= 170 &&
                g >= 170 &&
                r >= 185 &&
                (static_cast<int>(g) - static_cast<int>(b)) >= 60 &&
                r >= g) {
                dst[x] = 255;
            }
        }
    }
    return mask;
}

void compute_tile_feature(const ImageView& tile32, float* out_feat, float& out_energy) {
    // [3:26, 4:28] -> 23 rows x 24 cols x 3 channels = 1656 floats
    float energy = 0.0f;
    std::size_t idx = 0;
    const int ch = tile32.channels();
    for (int y = 3; y < 26; ++y) {
        const std::uint8_t* row = tile32.row(y);
        for (int x = 4; x < 28; ++x) {
            const float b = static_cast<float>(row[x * ch + 0]) - 75.0f;
            const float g = static_cast<float>(row[x * ch + 1]) - 83.0f;
            const float r = static_cast<float>(row[x * ch + 2]) - 90.0f;
            const float mean = (b + g + r) / 3.0f;
            const float fb = b + 1.2f * (b - mean);
            const float fg = g + 1.2f * (g - mean);
            const float fr = r + 1.2f * (r - mean);
            out_feat[idx++] = fb;
            out_feat[idx++] = fg;
            out_feat[idx++] = fr;
            energy += fb * fb + fg * fg + fr * fr;
        }
    }
    out_energy = energy;
}

} // namespace

FlowerVision::FlowerVision(double vertical_scale, double horizontal_scale)
    : sy_(vertical_scale), sx_(horizontal_scale) {}

bool FlowerVision::load_from_resolver(const ResourceResolver& resolver) {
    const auto names_path = resolver.resolve_data("flower_inventory/names.json");
    const auto plant_path = resolver.resolve_data("flower_ui/plant.npy");
    if (!names_path || !plant_path) return false;
    return load_from_dirs(names_path->parent_path(), plant_path->parent_path());
}

bool FlowerVision::load_from_dirs(const std::filesystem::path& inventory_dir,
                                  const std::filesystem::path& ui_dir) {
    loaded_ = false;
    names_.clear();
    icon_features_.clear();
    icon_energy_.clear();
    icon_count_ = 0;
    // 重载花名目录时同步清空旧原型库，防止与新 names_ 索引错位。
    flower_bank_.reset();

    // 1. 读取花名清单 names.json
    {
        std::ifstream ifs(inventory_dir / "names.json", std::ios::binary);
        if (!ifs) return false;
        std::string text((std::istreambuf_iterator<char>(ifs)), std::istreambuf_iterator<char>());
        const auto parsed = parse_json(text);
        if (!parsed.ok() || !parsed.value.is_array() || parsed.value.as_array().empty()) {
            return false;
        }
        names_.reserve(parsed.value.as_array().size());
        for (const auto& item : parsed.value.as_array()) {
            if (!item.is_string()) return false;
            names_.push_back(item.as_string());
        }
    }

    // 2. 读取花卡图标特征 icons.npy: (2*num_names, 32, 32, 3) uint8
    {
        const auto arr = load_npy_file(inventory_dir / "icons.npy");
        if (!arr || (arr->descr != "|u1" && arr->descr != "<u1") ||
            arr->shape.size() != 4 || arr->shape[1] != 32 || arr->shape[2] != 32 || arr->shape[3] != 3) {
            return false;
        }
        if (arr->shape[0] != names_.size() * 2) return false;
        icon_count_ = static_cast<int>(arr->shape[0]);
        icon_features_.assign(static_cast<std::size_t>(icon_count_) * kFeatureDim, 0.0f);
        icon_energy_.assign(static_cast<std::size_t>(icon_count_), 0.0f);
        const std::size_t tile_bytes = 32 * 32 * 3;
        for (int i = 0; i < icon_count_; ++i) {
            ImageView tile(arr->raw.data() + static_cast<std::size_t>(i) * tile_bytes, 32, 32, 3, 32 * 3);
            compute_tile_feature(tile,
                                 icon_features_.data() + static_cast<std::size_t>(i) * kFeatureDim,
                                 icon_energy_[static_cast<std::size_t>(i)]);
        }
    }

    // 3. 读取 UI 按钮模板与数字图集
    auto load_g = [&](const char* fname, Image& dst) -> bool {
        auto img = load_npy_gray8(ui_dir / fname);
        if (!img) return false;
        dst = std::move(*img);
        return true;
    };
    auto load_c = [&](const char* fname, Image& dst) -> bool {
        auto img = load_npy_bgr24(ui_dir / fname);
        if (!img) return false;
        dst = std::move(*img);
        return true;
    };
    if (!load_g("plant.npy", ui_.plant) ||
        !load_g("flower.npy", ui_.flower) ||
        !load_g("ten.npy", ui_.ten) ||
        !load_g("selector.npy", ui_.selector) ||
        !load_c("brush.npy", ui_.brush) ||
        !load_c("moon.npy", ui_.moon) ||
        !load_c("items.npy", ui_.items)) {
        return false;
    }

    const auto digits_arr = load_npy_file(ui_dir / "digits.npy");
    const auto labels_arr = load_npy_file(ui_dir / "labels.npy");
    if (!digits_arr || !labels_arr) return false;
    if ((digits_arr->descr != "|u1" && digits_arr->descr != "<u1") ||
        digits_arr->shape.size() != 3 || digits_arr->shape[1] != 12 || digits_arr->shape[2] != 8) {
        return false;
    }
    if ((labels_arr->descr != "<i4" && labels_arr->descr != "i4") ||
        labels_arr->shape.size() != 1 || labels_arr->shape[0] != digits_arr->shape[0]) {
        return false;
    }
    ui_.digit_count = static_cast<int>(digits_arr->shape[0]);
    ui_.digits = digits_arr->raw;
    ui_.labels.resize(static_cast<std::size_t>(ui_.digit_count));
    std::memcpy(ui_.labels.data(), labels_arr->raw.data(), labels_arr->raw.size());

    ui_.collapse = make_collapse_glyph();
    loaded_ = true;
    return true;
}

Image FlowerVision::make_collapse_glyph() {
    // 20x20 收起图标合成字形（与上游 PR #1802 cv2.fillConvexPoly 光栅化结果逐像素对齐）。
    Image glyph(20, 20, PixelFormat::Gray8, 0);
    auto fill_span = [&](int y, int x0, int x1) {
        std::uint8_t* row = glyph.row(y);
        for (int x = x0; x < x1; ++x) {
            row[x] = 255u;
        }
    };
    fill_span(3, 5, 14);
    fill_span(4, 3, 16);
    fill_span(5, 3, 16);
    fill_span(8, 4, 16);
    fill_span(9, 3, 17);
    fill_span(10, 3, 17);
    fill_span(11, 3, 17);
    fill_span(12, 4, 16);
    fill_span(13, 5, 15);
    fill_span(14, 7, 14);
    fill_span(15, 8, 12);
    fill_span(16, 9, 11);
    return glyph;
}

void FlowerVision::set_item_recognizer(const BackpackItemRecognizer* rec) noexcept {
    item_recognizer_ = rec;
}

BackpackScanOptions FlowerVision::make_flower_bank_match_options(
    ActiveExecutionProvider active_ep) noexcept {
    BackpackScanOptions opts{};
    if (active_ep == ActiveExecutionProvider::Ncnn) {
        opts.min_top1_cos = kFlowerBankMinCosNcnn;
        opts.min_margin = kFlowerBankMinMarginNcnn;
    } else {
        opts.min_top1_cos = kFlowerBankMinCosOrt;
        opts.min_margin = kFlowerBankMinMarginOrt;
    }
    opts.skip_empty_check = true;
    return opts;
}

bool FlowerVision::set_flower_bank(BackpackPrototypeBank bank) {
    if (!loaded_ || names_.empty() || !bank.loaded()) {
        flower_bank_.reset();
        return false;
    }
    if (names_.size() > static_cast<std::size_t>(std::numeric_limits<int>::max() / 2)) {
        flower_bank_.reset();
        return false;
    }
    const int expected_classes = static_cast<int>(names_.size() * 2u);
    if (bank.num_classes() != expected_classes) {
        flower_bank_.reset();
        perception::onnx::ModelDiagnostics::instance().emit_log(
            common::LogLevel::Info,
            "flower_dock_bank 类别数(" + std::to_string(bank.num_classes()) +
                ")与 2*names(" + std::to_string(expected_classes) + ")不一致，回退 icons.npy");
        return false;
    }
    if (bank.has_catalog()) {
        // 校验 2*i(花苞) / 2*i+1(花株) 目录名与 names_ 严格对齐，拦截资产版本错位导致的静默错识别。
        for (int k = 0; k < expected_classes; ++k) {
            const BackpackCatalogEntry* e = bank.entry(k);
            const std::string& expected_name = names_[static_cast<std::size_t>(k / 2)];
            if (e != nullptr && !e->canonical_name.empty() && e->canonical_name != expected_name) {
                flower_bank_.reset();
                perception::onnx::ModelDiagnostics::instance().emit_log(
                    common::LogLevel::Info,
                    "flower_dock_catalog 索引 " + std::to_string(k) + " 花名不匹配（期望 " +
                        expected_name + "，实际 " + e->canonical_name + "），回退 icons.npy");
                return false;
            }
        }
    }
    flower_bank_ = std::move(bank);
    return true;
}

bool FlowerVision::load_flower_bank_files(const std::filesystem::path& bank_path,
                                          const std::filesystem::path& catalog_path) {
    if (!loaded_ || names_.empty() || bank_path.empty()) {
        flower_bank_.reset();
        return false;
    }
    BackpackPrototypeBank next;
    const auto res = next.load(bank_path, catalog_path);
    if (!res.ok()) {
        flower_bank_.reset();
        perception::onnx::ModelDiagnostics::instance().emit_log(
            common::LogLevel::Info,
            "flower_dock_bank 加载失败，回退 icons.npy: " + res.error);
        return false;
    }
    return set_flower_bank(std::move(next));
}

bool FlowerVision::load_flower_bank(const ResourceResolver& resolver) {
    if (!loaded_ || names_.empty()) {
        flower_bank_.reset();
        return false;
    }
    const auto bank_path = resolver.resolve_model(kFlowerDockBankRelPath);
    if (!bank_path.has_value()) {
        flower_bank_.reset();
        return false;
    }
    std::filesystem::path catalog_path;
    if (const auto cat_opt = resolver.resolve_model(kFlowerDockCatalogRelPath); cat_opt.has_value()) {
        std::error_code ec;
        if (std::filesystem::is_regular_file(*cat_opt, ec) && !ec) {
            catalog_path = *cat_opt;
        }
    }
    return load_flower_bank_files(*bank_path, catalog_path);
}

std::optional<Point> FlowerVision::match_ui(const ImageView& image, std::string_view name) const {
    if (!loaded_ || image.empty()) return std::nullopt;
    const Image* src_tpl = nullptr;
    if (name == "plant") src_tpl = &ui_.plant;
    else if (name == "flower") src_tpl = &ui_.flower;
    else if (name == "ten") src_tpl = &ui_.ten;
    else if (name == "selector") src_tpl = &ui_.selector;
    else if (name == "collapse") src_tpl = &ui_.collapse;
    else if (name == "brush") src_tpl = &ui_.brush;
    else if (name == "moon") src_tpl = &ui_.moon;
    else if (name == "items") src_tpl = &ui_.items;
    else return std::nullopt;

    const int tw = std::max(1, static_cast<int>(std::lround(static_cast<double>(src_tpl->width()) * sx_)));
    const int th = std::max(1, static_cast<int>(std::lround(static_cast<double>(src_tpl->height()) * sy_)));
    if (image.width() < tw || image.height() < th) return std::nullopt;

    Image target = (tw == src_tpl->width() && th == src_tpl->height())
                       ? src_tpl->clone()
                       : resize(src_tpl->view(), tw, th, InterpMode::Area);
    Image search_img;
    ImageView search_view = image;
    if (target.channels() == 3 && image.channels() == 4) {
        search_img = to_bgr24(image);
        search_view = search_img.view();
    } else if (target.channels() != image.channels()) {
        return std::nullopt;
    }

    const MatchResult m = match_template_best(search_view, target.view(), MatchMethod::CCoeffNormed);
    if (m.valid && m.score >= 0.74) {
        return Point{m.location.x + tw / 2, m.location.y + th / 2};
    }
    return std::nullopt;
}

std::optional<std::pair<double, Point>> FlowerVision::match_template_scored(
    const ImageView& image,
    const ImageView& target) {
    if (image.empty() || target.empty() || image.channels() != target.channels()) {
        return std::nullopt;
    }
    if (image.width() < target.width() || image.height() < target.height()) {
        return std::nullopt;
    }
    const MatchResult m = match_template_best(image, target, MatchMethod::CCoeffNormed);
    if (!m.valid) return std::nullopt;
    return std::make_pair(static_cast<double>(m.score), m.location);
}

Image FlowerVision::strip_bright_background(const ImageView& mask, const ImageView& target) {
    const int mw = mask.width();
    const int mh = mask.height();
    const int tw = target.width();
    const int th = target.height();
    if (mw <= 0 || mh <= 0 || tw <= 0 || th <= 0) {
        return Image::from_view(mask);
    }
    int max_area = 0;
    for (int y = 0; y < th; ++y) {
        const std::uint8_t* trow = target.row(y);
        for (int x = 0; x < tw; ++x) {
            if (trow[x] > 127u) ++max_area;
        }
    }
    Image out(mw, mh, PixelFormat::Gray8, 0);
    std::vector<std::uint8_t> visited(static_cast<std::size_t>(mw * mh), 0u);
    std::vector<Point> queue;
    std::vector<Point> comp;
    queue.reserve(128);
    comp.reserve(128);
    static constexpr std::array<std::pair<int, int>, 4> kDirs = {{{1, 0}, {-1, 0}, {0, 1}, {0, -1}}};

    for (int y = 0; y < mh; ++y) {
        const std::uint8_t* mrow = mask.row(y);
        for (int x = 0; x < mw; ++x) {
            const std::size_t idx = static_cast<std::size_t>(y * mw + x);
            if (mrow[x] == 0u || visited[idx] != 0u) continue;
            visited[idx] = 1u;
            queue.clear();
            comp.clear();
            queue.push_back(Point{x, y});
            int min_x = x, max_x = x, min_y = y, max_y = y;
            for (std::size_t head = 0; head < queue.size(); ++head) {
                const Point cur = queue[head];
                comp.push_back(cur);
                min_x = std::min(min_x, cur.x);
                max_x = std::max(max_x, cur.x);
                min_y = std::min(min_y, cur.y);
                max_y = std::max(max_y, cur.y);
                for (const auto& [dx, dy] : kDirs) {
                    const int nx = cur.x + dx;
                    const int ny = cur.y + dy;
                    if (nx < 0 || nx >= mw || ny < 0 || ny >= mh) continue;
                    const std::size_t nidx = static_cast<std::size_t>(ny * mw + nx);
                    if (visited[nidx] != 0u || mask.row(ny)[nx] == 0u) continue;
                    visited[nidx] = 1u;
                    queue.push_back(Point{nx, ny});
                }
            }
            const int cw = max_x - min_x + 1;
            const int ch = max_y - min_y + 1;
            if (static_cast<int>(comp.size()) <= max_area && cw <= tw && ch <= th) {
                for (const Point& pt : comp) {
                    out.row(pt.y)[pt.x] = 255u;
                }
            }
        }
    }
    return out;
}

bool FlowerVision::ten_digits_present(const ImageView& patch, const ImageView& target) {
    const int w = target.width();
    const int h = target.height();
    if (w <= 0 || h <= 0 || patch.width() != w || patch.height() != h) return false;
    const int s1 = static_cast<int>(std::lround(static_cast<double>(w) * 12.0 / 44.0));
    const int s2 = static_cast<int>(std::lround(static_cast<double>(w) * 25.0 / 44.0));
    const std::array<std::tuple<int, int, double>, 2> bands = {
        std::make_tuple(0, s1, 0.68),
        std::make_tuple(s1, s2, 0.64),
    };
    auto has_variance = [](const ImageView& view) -> bool {
        if (view.empty()) return false;
        const std::uint8_t first = view.row(0)[0];
        for (int y = 0; y < view.height(); ++y) {
            const std::uint8_t* row = view.row(y);
            for (int x = 0; x < view.width(); ++x) {
                if (row[x] != first) return true;
            }
        }
        return false;
    };
    for (const auto& [left, right, min_score] : bands) {
        if (right <= left || left < 0 || right > w) return false;
        const ImageView sub_p = patch.subview(Rect{left, 0, right - left, h});
        const ImageView sub_t = target.subview(Rect{left, 0, right - left, h});
        if (!has_variance(sub_p) || !has_variance(sub_t)) return false;
        const MatchResult m = match_template_best(sub_p, sub_t, MatchMethod::CCoeffNormed);
        if (!m.valid || static_cast<double>(m.score) < min_score) return false;
    }
    return true;
}

std::optional<Point> FlowerVision::match_in_quiet(const ImageView& frame,
                                                  std::string_view name,
                                                  const Rect& roi_rect) const {
    if (!loaded_ || frame.empty() || frame.channels() < 3) return std::nullopt;
    if (roi_rect.w <= 0 || roi_rect.h <= 0 ||
        roi_rect.x < 0 || roi_rect.y < 0 ||
        roi_rect.x >= frame.width() || roi_rect.y >= frame.height()) {
        return std::nullopt;
    }
    const ImageView roi = frame.subview(roi_rect);
    if (roi.empty()) return std::nullopt;

    const Image mask = in_range_bgr(roi, {160, 200, 210}, {255, 255, 255});
    auto p = match_ui(mask.view(), name);
    if (!p) {
        // 雪地背景也会落入白字阈值区间，改在高光通道上比对字形对比度，并保留 B>=160 下限以排除金色元素（#1508）。
        const Image gray = to_gray8(roi);
        Image highlights(roi.width(), roi.height(), PixelFormat::Gray8, 0);
        const int ch = roi.channels();
        for (int y = 0; y < roi.height(); ++y) {
            const std::uint8_t* src_row = roi.row(y);
            const std::uint8_t* gray_row = gray.row(y);
            std::uint8_t* dst_row = highlights.row(y);
            for (int x = 0; x < roi.width(); ++x) {
                if (src_row[x * ch] >= 160u) {
                    const int gv = static_cast<int>(gray_row[x]);
                    dst_row[x] = static_cast<std::uint8_t>(gv > 190 ? (gv - 190) : 0);
                }
            }
        }
        p = match_ui(highlights.view(), name);
    }
    if (p) {
        return Point{roi_rect.x + p->x, roi_rect.y + p->y};
    }
    return std::nullopt;
}

std::optional<Point> FlowerVision::match_ten(const ImageView& frame,
                                             const ImageView& roi,
                                             Point offset,
                                             const Image& mask) const {
    const int tw = std::max(1, static_cast<int>(std::lround(static_cast<double>(ui_.ten.width()) * sx_)));
    const int th = std::max(1, static_cast<int>(std::lround(static_cast<double>(ui_.ten.height()) * sy_)));
    const Image target = (tw == ui_.ten.width() && th == ui_.ten.height())
                             ? ui_.ten.clone()
                             : resize(ui_.ten.view(), tw, th, InterpMode::Area);
    last_ten_scores_.clear();
    auto round4 = [](double v) -> double { return std::round(v * 10000.0) / 10000.0; };
    auto accept = [&](int lx, int ly) -> Point {
        return Point{offset.x + lx + tw / 2, offset.y + ly + th / 2};
    };

    if (const auto hit = match_template_scored(mask.view(), target.view())) {
        last_ten_scores_["mask"] = round4(hit->first);
        if (hit->first >= 0.74) {
            return accept(hit->second.x, hit->second.y);
        }
    }

    const Image gray = to_gray8(roi);
    Image highlights(roi.width(), roi.height(), PixelFormat::Gray8, 0);
    const int ch = roi.channels();
    for (int y = 0; y < roi.height(); ++y) {
        const std::uint8_t* src_row = roi.row(y);
        const std::uint8_t* gray_row = gray.row(y);
        std::uint8_t* dst_row = highlights.row(y);
        for (int x = 0; x < roi.width(); ++x) {
            if (src_row[x * ch] >= 160u) {
                const int gv = static_cast<int>(gray_row[x]);
                dst_row[x] = static_cast<std::uint8_t>(gv > 190 ? (gv - 190) : 0);
            }
        }
    }
    if (const auto hit = match_template_scored(highlights.view(), target.view())) {
        last_ten_scores_["highlights"] = round4(hit->first);
        if (hit->first >= 0.74) {
            return accept(hit->second.x, hit->second.y);
        }
    }

    // PR #1793：浅黄白/混合雪地树冠背景下，以 selector 为锚点剥离大块亮背景连通域并逐位核验「1」「0」两数字。
    const auto selector = match_in_quiet(frame, "selector", Rect{1160, 75, 1275 - 1160, 200 - 75});
    if (!selector) return std::nullopt;
    const int dx_min = static_cast<int>(std::lround(42.0 * sx_));
    const int dx_max = static_cast<int>(std::lround(78.0 * sx_));
    const int dy_tol = std::max(8, static_cast<int>(std::lround(12.0 * sy_)));
    const int sx1 = std::max(0, selector->x - dx_max - tw / 2 - offset.x);
    const int sx2 = std::min(roi.width(), selector->x - dx_min + (tw - tw / 2) - offset.x);
    const int sy1 = std::max(0, selector->y - dy_tol - th / 2 - offset.y);
    const int sy2 = std::min(roi.height(), selector->y + dy_tol + (th - th / 2) - offset.y);
    if (sy2 - sy1 < th || sx2 - sx1 < tw) return std::nullopt;

    std::optional<double> best_below;
    std::optional<double> best_digits_rejected;
    static constexpr std::array<std::uint8_t, 3> kRLows = {240u, 230u, 210u};
    for (std::uint8_t r_low : kRLows) {
        const Image cand_owned =
            (r_low == 210u) ? Image{} : in_range_bgr(roi, {160u, 200u, r_low}, {255u, 255u, 255u});
        const ImageView cand_view = (r_low == 210u) ? mask.view() : cand_owned.view();
        const Image stripped = strip_bright_background(cand_view, target.view());
        const ImageView band = stripped.subview(Rect{sx1, sy1, sx2 - sx1, sy2 - sy1});
        const auto hit = match_template_scored(band, target.view());
        if (!hit) continue;
        const double score = hit->first;
        const Point loc = hit->second;
        if (score >= 0.74) {
            const ImageView patch = band.subview(Rect{loc.x, loc.y, tw, th});
            if (ten_digits_present(patch, target.view())) {
                last_ten_scores_["bright_bg"] = round4(score);
                return accept(sx1 + loc.x, sy1 + loc.y);
            }
            if (!best_digits_rejected || score > *best_digits_rejected) {
                best_digits_rejected = score;
            }
        } else if (!best_below || score > *best_below) {
            best_below = score;
        }
    }
    if (best_below) {
        last_ten_scores_["bright_bg"] = round4(*best_below);
    }
    if (best_digits_rejected) {
        last_ten_scores_["bright_bg_digits_rejected"] = round4(*best_digits_rejected);
    }
    return std::nullopt;
}

std::optional<Point> FlowerVision::button(const ImageView& frame, std::string_view name) const {
    if (!loaded_ || frame.empty() || frame.channels() < 3) return std::nullopt;
    if (name == "brush" || name == "moon" || name == "items") {
        const ImageView roi = frame.subview(Rect{0, 0, 275, 110});
        return match_ui(roi, name);
    }

    Rect r{};
    if (name == "plant") {
        r = Rect{410, 472, 1100 - 410, 590 - 472};
    } else if (name == "flower") {
        r = kFlowerTabRoi;
    } else if (name == "ten") {
        const int x2 = 1280 - static_cast<int>(std::lround(70.0 * sx_));
        if (x2 <= 1070) return std::nullopt;
        r = Rect{1070, 75, x2 - 1070, 200 - 75};
        const ImageView roi = frame.subview(r);
        if (roi.empty()) return std::nullopt;
        const Image mask = in_range_bgr(roi, {160, 200, 210}, {255, 255, 255});
        return match_ten(frame, roi, Point{r.x, r.y}, mask);
    } else if (name == "selector") {
        r = Rect{1160, 75, 1275 - 1160, 200 - 75};
    } else {
        return std::nullopt;
    }

    return match_in_quiet(frame, name, r);
}

bool FlowerVision::flowers_open(const ImageView& frame) const {
    if (!loaded_ || frame.empty() || frame.channels() < 3) return false;
    // 只有选中状态的花卉栏才是黄底深色花形；暖色地面上的未选中白花仍属于待点击按钮（#1508）。
    const ImageView roi = frame.subview(kFlowerTabRoi);
    if (roi.empty()) return false;
    const Image yellow = tab_yellow_mask(roi);
    for (const auto& box : sorted_component_rects(yellow.view())) {
        if (static_cast<double>(box.w) < 39.0 * sx_ || static_cast<double>(box.w) > 56.0 * sx_ ||
            static_cast<double>(box.h) < 39.0 * sy_ || static_cast<double>(box.h) > 56.0 * sy_) {
            continue;
        }
        if (mask_mean_u8(yellow.subview(box)) <= 95.0) {
            continue;
        }
        const Image gray = to_gray8(roi.subview(box));
        Image glyph(gray.width(), gray.height(), PixelFormat::Gray8, 0);
        for (int y = 0; y < gray.height(); ++y) {
            const std::uint8_t* sr = gray.row(y);
            std::uint8_t* dr = glyph.row(y);
            for (int x = 0; x < gray.width(); ++x) {
                dr[x] = static_cast<std::uint8_t>(255u - sr[x]);
            }
        }
        if (match_ui(glyph.view(), "flower").has_value()) {
            return true;
        }
    }
    return false;
}

std::optional<Point> FlowerVision::collapse_button(const ImageView& frame) const {
    if (!loaded_ || frame.empty() || frame.channels() < 3) return std::nullopt;
    if (!match_in_quiet(frame, "selector", Rect{1160, 75, 1275 - 1160, 200 - 75})) {
        return std::nullopt;
    }
    if (match_in_quiet(frame, "plant", Rect{410, 472, 1100 - 410, 590 - 472})) {
        return std::nullopt;
    }
    const auto plant_pt = match_in_quiet(frame, "plant", kRaisedPlantRoi);
    if (!plant_pt) return std::nullopt;

    const int half_h = static_cast<int>(std::lround(28.0 * sy_));
    const int x1 = std::min(frame.width() - 1, plant_pt->x + static_cast<int>(std::lround(180.0 * sx_)));
    const int y1 = std::max(0, plant_pt->y - half_h);
    const int x2 = std::min(frame.width(), 1275);
    const int y2 = std::min(frame.height(), plant_pt->y + half_h);
    if (x2 <= x1 || y2 <= y1) return std::nullopt;

    const auto cand = match_in_quiet(frame, "collapse", Rect{x1, y1, x2 - x1, y2 - y1});
    if (!cand) return std::nullopt;

    // 校验深色药丸底衬对比度：中位灰度 < 150 且 95 分位 - 中位 >= 60，拦截雪地/背景误命中。
    const int rx = std::max(1, static_cast<int>(std::lround(16.0 * sx_)));
    const int ry = std::max(1, static_cast<int>(std::lround(16.0 * sy_)));
    const int px1 = std::max(0, cand->x - rx);
    const int py1 = std::max(0, cand->y - ry);
    const int px2 = std::min(frame.width(), cand->x + rx);
    const int py2 = std::min(frame.height(), cand->y + ry);
    if (px2 <= px1 || py2 <= py1) return std::nullopt;

    const Image pill_gray = to_gray8(frame.subview(Rect{px1, py1, px2 - px1, py2 - py1}));
    std::vector<std::uint8_t> vals;
    vals.reserve(static_cast<std::size_t>(pill_gray.width() * pill_gray.height()));
    for (int y = 0; y < pill_gray.height(); ++y) {
        const std::uint8_t* row = pill_gray.row(y);
        vals.insert(vals.end(), row, row + pill_gray.width());
    }
    const double med = linear_quantile_u8(vals, 0.50);
    const double p95 = linear_quantile_u8(vals, 0.95);
    if (med >= 150.0 || (p95 - med) < 60.0) {
        return std::nullopt;
    }
    return cand;
}

std::optional<std::string> FlowerVision::menu_stage(const ImageView& frame) const {
    if (!button(frame, "selector")) return std::nullopt;
    const auto plant = button(frame, "plant");
    if (!plant) {
        return match_in_quiet(frame, "plant", kRaisedPlantRoi).has_value()
                   ? std::optional<std::string>("raised")
                   : std::nullopt;
    }
    const int y1 = plant->y + static_cast<int>(std::lround(14.0 * sy_));
    const int y2 = plant->y + static_cast<int>(std::lround(23.0 * sy_));
    if (y2 <= y1) return std::nullopt;
    const ImageView underline = frame.subview(Rect{plant->x - 13, y1, 26, y2 - y1});
    if (underline.empty()) return std::nullopt;
    if (mask_mean_u8(tab_yellow_mask(underline).view()) < 65.0) {
        return std::string("items");
    }
    if (flowers_open(frame)) {
        return std::string("flowers");
    }
    return button(frame, "flower").has_value() ? std::optional<std::string>("plants") : std::nullopt;
}

bool FlowerVision::selector_open(const ImageView& frame, Point pt) const {
    const ImageView area = frame.subview(Rect{pt.x - 90, pt.y - 10, 80, 20});
    if (area.empty()) return false;
    const Image yellow = in_range_bgr(area, {50, 185, 212}, {158, 255, 255});
    return mask_mean_u8(yellow.view()) > 95.0;
}

std::optional<std::pair<int, int>> FlowerVision::page_progress(const ImageView& frame) const {
    if (frame.empty() || frame.height() < 715 || frame.channels() < 3) return std::nullopt;
    const ImageView area = frame.subview(Rect{0, 692, frame.width(), 715 - 692});
    Image mask = in_range_bgr(area, {110, 122, 125}, {135, 148, 153});
    const Image horiz = make_rect_kernel(35, 1);
    mask = dilate_binary(erode_binary(mask.view(), horiz.view(), 1).view(), horiz.view(), 1);
    std::optional<std::pair<int, int>> best;
    int best_w = -1;
    for (const auto& box : sorted_component_rects(mask.view())) {
        if (box.w > 60 && box.h >= 5 && box.h <= 15 && box.w > best_w) {
            best_w = box.w;
            best = std::make_pair(box.x, box.x + box.w);
        }
    }
    return best;
}

std::optional<int> FlowerVision::card_shift(const ImageView& before,
                                            const ImageView& after,
                                            int direction,
                                            int advance,
                                            int thumb_width) const {
    if (thumb_width <= 0 || (direction != 1 && direction != -1)) return std::nullopt;
    const double expected = static_cast<double>(advance) * (1280.0 - 70.0 * sx_) /
                            static_cast<double>(thumb_width);
    auto edge = card_boxes(before, false);
    if (direction > 0) {
        std::reverse(edge.begin(), edge.end());
    }
    const auto current = card_boxes(after, false);
    const std::size_t limit = std::min<std::size_t>(3, edge.size());
    for (std::size_t i = 0; i < limit; ++i) {
        const Rect& source = edge[i];
        const int src_center = source.x + source.w / 2;
        std::optional<int> src_icon;
        for (const auto& target : current) {
            const int shift = (src_center - (target.x + target.w / 2)) * direction;
            if (std::abs(static_cast<double>(shift) - expected) >= static_cast<double>(source.w) / 2.0) {
                continue;
            }
            if (!src_icon) {
                src_icon = identify_tile(card_tile(before, source));
            }
            if (!src_icon) break;
            const auto dst_icon = identify_tile(card_tile(after, target));
            if (dst_icon && *dst_icon == *src_icon) {
                return shift;
            }
        }
    }
    return std::nullopt;
}

std::vector<Rect> FlowerVision::split_card_blob(const Image& mask,
                                                int x,
                                                int y,
                                                int w,
                                                int h) const {
    const double min_w = 75.0 * sx_;
    const double max_w = 83.0 * sx_;
    const double min_h = 76.0 * sy_;
    const double max_h = 84.0 * sy_;
    const int expected_h = static_cast<int>(std::lround(80.0 * sy_));
    const int strip = static_cast<int>(std::lround(28.0 * sy_));
    const int dock_card_bot = static_cast<int>(std::lround(720.0 - 30.0 * sy_)) - 594;
    const int top_band = std::max(1, static_cast<int>(std::lround(6.0 * sy_)));
    const int lower_top = std::max(y, y + h - strip);
    const int lower_h = (y + h) - lower_top;
    if (lower_h <= 0 || w <= 0) return {};

    const ImageView lower_roi = mask.subview(Rect{x, lower_top, w, lower_h});
    std::vector<Rect> recovered;
    for (const auto& sub : sorted_component_rects(lower_roi)) {
        if (static_cast<double>(sub.w) < min_w || static_cast<double>(sub.w) > max_w ||
            sub.h < static_cast<int>(std::lround(20.0 * sy_))) {
            continue;
        }
        const int card_x = x + sub.x;
        const int card_bot = lower_top + sub.y + sub.h;
        int first_any = -1;
        int first_dense = -1;
        for (int ry = y; ry < card_bot; ++ry) {
            const std::uint8_t* row = mask.row(ry);
            int cnt = 0;
            for (int rx = card_x; rx < card_x + sub.w; ++rx) {
                if (row[rx] != 0) ++cnt;
            }
            if (cnt > 0 && first_any < 0) first_any = ry;
            if (static_cast<double>(cnt) >= 0.45 * static_cast<double>(sub.w) && first_dense < 0) {
                first_dense = ry;
            }
        }
        if (first_any < 0) continue;
        int card_top = first_any;
        int card_h = card_bot - card_top;
        if (static_cast<double>(card_h) > max_h && first_dense >= 0) {
            card_top = first_dense;
            card_h = card_bot - card_top;
        }
        if (static_cast<double>(card_h) > max_h && static_cast<double>(w) > max_w &&
            std::abs(card_bot - dock_card_bot) <= static_cast<int>(std::lround(10.0 * sy_))) {
            card_top = card_bot - expected_h;
            card_h = expected_h;
        }
        if (static_cast<double>(card_h) < min_h || static_cast<double>(card_h) > max_h || card_top < 0) {
            continue;
        }

        int total_on = 0;
        int max_top_row = 0;
        for (int ry = card_top; ry < card_bot; ++ry) {
            const std::uint8_t* row = mask.row(ry);
            int rsum = 0;
            for (int rx = card_x; rx < card_x + sub.w; ++rx) {
                if (row[rx] != 0) ++rsum;
            }
            total_on += rsum;
            if (ry - card_top < top_band) {
                max_top_row = std::max(max_top_row, rsum);
            }
        }
        const double mean_on = static_cast<double>(total_on) / static_cast<double>(card_h * sub.w);
        if (mean_on >= 0.35 && static_cast<double>(max_top_row) >= 0.45 * static_cast<double>(sub.w)) {
            recovered.push_back(Rect{card_x, card_top + 594, sub.w, card_h});
        }
    }
    return recovered;
}

std::vector<Rect> FlowerVision::card_boxes(const ImageView& frame, bool highlighted) const {
    if (frame.empty() || frame.height() <= 594 || frame.channels() < 3) return {};
    const ImageView area = frame.subview(Rect{0, 594, frame.width(), frame.height() - 594});
    const std::array<std::uint8_t, 3> low =
        highlighted ? std::array<std::uint8_t, 3>{84, 95, 99}
                    : std::array<std::uint8_t, 3>{64, 73, 80};
    const std::array<std::uint8_t, 3> high =
        highlighted ? std::array<std::uint8_t, 3>{105, 118, 129}
                    : std::array<std::uint8_t, 3>{86, 94, 102};

    Image mask = in_range_bgr(area, low, high);
    const int ch = area.channels();
    for (int y = 0; y < area.height(); ++y) {
        const std::uint8_t* arow = area.row(y);
        std::uint8_t* mrow = mask.row(y);
        for (int x = 0; x < area.width(); ++x) {
            if (mrow[x] == 0) continue;
            const int b = arow[x * ch + 0];
            const int g = arow[x * ch + 1];
            const int r = arow[x * ch + 2];
            if ((r - g) < 3 || (g - b) < 3) {
                mrow[x] = 0;
            }
        }
    }

    const Image vert = make_rect_kernel(1, 3);
    mask = dilate_binary(erode_binary(mask.view(), vert.view(), 1).view(), vert.view(), 1);
    mask = erode_binary(dilate_binary(mask.view(), vert.view(), 1).view(), vert.view(), 1);

    const double min_w = 75.0 * sx_;
    const double max_w = 83.0 * sx_;
    const double min_h = 76.0 * sy_;
    const double max_h = 84.0 * sy_;

    std::vector<Rect> boxes;
    for (const auto& box : sorted_component_rects(mask.view())) {
        if (static_cast<double>(box.w) < min_w || static_cast<double>(box.h) < min_h) {
            continue;
        }
        if (static_cast<double>(box.w) <= max_w && static_cast<double>(box.h) <= max_h) {
            boxes.push_back(Rect{box.x, box.y + 594, box.w, box.h});
        } else {
            auto split = split_card_blob(mask, box.x, box.y, box.w, box.h);
            boxes.insert(boxes.end(), split.begin(), split.end());
        }
    }
    std::sort(boxes.begin(), boxes.end(), [](const Rect& a, const Rect& b) {
        if (a.x != b.x) return a.x < b.x;
        if (a.y != b.y) return a.y < b.y;
        if (a.w != b.w) return a.w < b.w;
        return a.h < b.h;
    });
    return boxes;
}

Image FlowerVision::card_tile(const ImageView& frame, const Rect& box) {
    const ImageView sub = frame.subview(box);
    if (sub.empty()) return {};
    Image bgr = (sub.channels() == 3) ? Image::from_view(sub) : to_bgr24(sub);
    return resize(bgr.view(), 80, 80, InterpMode::Bilinear);
}

std::vector<FlowerStack> FlowerVision::stacks(const ImageView& frame) {
    std::vector<FlowerStack> result;
    unidentified_cards_ = 0;
    if (!loaded_) return result;
    for (const auto& box : card_boxes(frame, false)) {
        const Image tile = card_tile(frame, box);
        const auto match = identify_tile(tile);
        if (!match) {
            ++unidentified_cards_;
            continue;
        }
        FlowerStack st;
        st.name = names_[static_cast<std::size_t>(*match / 2)];
        st.bud = (*match % 2 == 0);
        st.count = read_count(tile);
        st.center = Point{box.x + box.w / 2, box.y + box.h / 2};
        st.card_size = {box.w, box.h};
        result.push_back(std::move(st));
    }
    return result;
}

std::optional<int> FlowerVision::identify_tile(const Image& tile) const {
    if (!loaded_ || icon_count_ < 2 || tile.width() != 80 || tile.height() != 80 || tile.channels() < 3) {
        return std::nullopt;
    }

    // 神经网络快路径：复用共享 BackpackItemRecognizer 主干 + 186 类 flower_dock_bank.bin，
    // 单次前向替代 10x8=80 次滑窗搜索。此处仅要求 model_ready()（匹配走自有 flower_bank_，
    // 不强依赖 4,043 类主背包库）；若 Uncertain、推理异常或熔断则无感回退下方 1656-D 匹配。
    if (item_recognizer_ != nullptr &&
        item_recognizer_->model_ready() &&
        !item_recognizer_->circuit_open() &&
        flower_bank_.loaded() &&
        flower_bank_.num_classes() == icon_count_) {
        if (const auto emb = item_recognizer_->extract_embedding(tile.view(), kFlowerTileIconCrop);
            emb.has_value()) {
            const BackpackScanOptions opts = make_flower_bank_match_options(emb->active_ep);
            const BackpackBankMatch match = flower_bank_.match(emb->emb.data(), opts);
            item_recognizer_->observe_external_bank_match(*emb, match, "flower_dock_bank");
            if (match.confidence == BackpackMatchConfidence::High &&
                match.top1_index >= 0 &&
                match.top1_index < icon_count_) {
                return match.top1_index;
            }
        }
    }

    std::vector<float> best_scores(static_cast<std::size_t>(icon_count_), -std::numeric_limits<float>::infinity());
    std::array<float, kFeatureDim> cand{};

    for (int y = 2; y < 10; ++y) {
        for (int x = 1; x < 11; ++x) {
            const Image crop32 = resize(tile.subview(Rect{x, y, 69, 69}), 32, 32, InterpMode::Area);
            float cand_energy = 0.0f;
            compute_tile_feature(crop32.view(), cand.data(), cand_energy);
            for (int k = 0; k < icon_count_; ++k) {
                const float* icon = icon_features_.data() + static_cast<std::size_t>(k) * kFeatureDim;
                float dot = 0.0f;
                for (int d = 0; d < kFeatureDim; ++d) {
                    dot += cand[static_cast<std::size_t>(d)] * icon[d];
                }
                const float denom = cand_energy + icon_energy_[static_cast<std::size_t>(k)];
                const float score = (denom > 1e-6f) ? (2.0f * dot / denom) : 0.0f;
                if (score > best_scores[static_cast<std::size_t>(k)]) {
                    best_scores[static_cast<std::size_t>(k)] = score;
                }
            }
        }
    }

    int best_idx = -1;
    float best_val = -std::numeric_limits<float>::infinity();
    float second_val = -std::numeric_limits<float>::infinity();
    for (int k = 0; k < icon_count_; ++k) {
        const float v = best_scores[static_cast<std::size_t>(k)];
        if (v > best_val) {
            second_val = best_val;
            best_val = v;
            best_idx = k;
        } else if (v > second_val) {
            second_val = v;
        }
    }
    if (best_idx >= 0 && best_val >= 0.90f && (best_val - second_val) >= 0.012f) {
        return best_idx;
    }
    return std::nullopt;
}

std::optional<int> FlowerVision::read_count(const Image& tile) const {
    if (!loaded_ || ui_.digit_count <= 0 || tile.width() != 80 || tile.height() != 80 || tile.channels() < 3) {
        return std::nullopt;
    }
    const ImageView roi = tile.subview(Rect{34, 55, 73 - 34, 73 - 55});
    const Image mask = in_range_bgr(roi, {126, 143, 149}, {186, 206, 215});
    std::vector<Rect> boxes;
    for (const auto& box : sorted_component_rects(mask.view())) {
        if (box.h >= 9 && box.h <= 15) {
            boxes.push_back(box);
        }
    }
    if (boxes.empty()) return std::nullopt;
    const double last_cx = static_cast<double>(boxes.back().x) + static_cast<double>(boxes.back().w) / 2.0;
    if (last_cx < 26.0 || last_cx > 32.0) return std::nullopt;

    int number = 0;
    for (const auto& box : boxes) {
        // 提取绿色通道并缩放到 (8, 12) 后与数字图集做 L1 距离匹配。
        Image green_patch(box.w, box.h, PixelFormat::Gray8);
        for (int y = 0; y < box.h; ++y) {
            const std::uint8_t* srow = roi.row(box.y + y);
            std::uint8_t* drow = green_patch.row(y);
            for (int x = 0; x < box.w; ++x) {
                drow[x] = srow[(box.x + x) * roi.channels() + 1];
            }
        }
        const Image digit = resize(green_patch.view(), 8, 12, InterpMode::Area);
        double best_err = std::numeric_limits<double>::infinity();
        int best_idx = -1;
        std::vector<double> errors(static_cast<std::size_t>(ui_.digit_count), 0.0);
        for (int k = 0; k < ui_.digit_count; ++k) {
            const std::uint8_t* tpl = ui_.digits.data() + static_cast<std::size_t>(k) * 96;
            int sum_abs = 0;
            for (int p = 0; p < 96; ++p) {
                sum_abs += std::abs(static_cast<int>(tpl[p]) - static_cast<int>(digit.data()[p]));
            }
            const double err = static_cast<double>(sum_abs) / 96.0;
            errors[static_cast<std::size_t>(k)] = err;
            if (err < best_err) {
                best_err = err;
                best_idx = k;
            }
        }
        if (best_idx < 0 || best_err > 22.0) return std::nullopt;
        const std::int32_t best_label = ui_.labels[static_cast<std::size_t>(best_idx)];
        double other_min = std::numeric_limits<double>::infinity();
        for (int k = 0; k < ui_.digit_count; ++k) {
            if (ui_.labels[static_cast<std::size_t>(k)] != best_label) {
                other_min = std::min(other_min, errors[static_cast<std::size_t>(k)]);
            }
        }
        if ((other_min - best_err) < 2.0) return std::nullopt;
        number = number * 10 + static_cast<int>(best_label);
    }
    return (number > 0) ? std::optional<int>(number) : std::nullopt;
}

} // namespace petit
