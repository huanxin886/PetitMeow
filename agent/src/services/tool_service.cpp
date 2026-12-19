#include "petit/services/tool_service.hpp"

#include <algorithm>
#include <array>
#include <cmath>
#include <filesystem>
#include <fstream>
#include <numbers>
#include <span>
#include <utility>

#include "petit/common/input/touch_actions.hpp"
#include "petit/common/runtime/timing.hpp"
#include "petit/common/text/ascii_str.hpp"
#include "petit/perception/ocr/ocr_utils.hpp"
#include "petit/png_loader.hpp"

namespace petit::services {

namespace {

bool rect_inside(const Rect& a, const Rect& b) noexcept {
    return !a.empty() && !b.empty() && a.x >= b.x && a.y >= b.y &&
           static_cast<std::int64_t>(a.x) + a.w <= static_cast<std::int64_t>(b.x) + b.w &&
           static_cast<std::int64_t>(a.y) + a.h <= static_cast<std::int64_t>(b.y) + b.h;
}

Rect centered_rect(Point c, int r) noexcept { return {c.x - r, c.y - r, 2 * r + 1, 2 * r + 1}; }

template <std::size_t N>
bool is_one_of(std::string_view text, const std::array<std::string_view, N>& vals) noexcept {
    return std::ranges::find(vals, text) != vals.end();
}

int luma_at_clamped(const ImageView& frame, int x, int y) noexcept {
    const auto* p = frame.ptr(std::clamp(x, 0, frame.width() - 1), std::clamp(y, 0, frame.height() - 1));
    return (static_cast<int>(p[0]) * 114 + static_cast<int>(p[1]) * 587 + static_cast<int>(p[2]) * 299) / 1000;
}

// 校验主动作钮中心亮白图标是否具有单连通且非对称的「斧柄 + 单侧宽刃」几何特征（收编自 axe_probe）。
bool has_axe_geometry(const ImageView& glyph) {
    constexpr int kGrid = 48;
    const Image small = resize(glyph, kGrid, kGrid, InterpMode::Area);
    if (small.empty()) return false;
    Image mask(kGrid, kGrid, PixelFormat::Gray8, 0);
    int total = 0;
    for (int y = 2; y < kGrid - 2; ++y) {
        for (int x = 2; x < kGrid - 2; ++x) {
            const auto* p = small.ptr(x, y);
            const int hi = std::max({p[0], p[1], p[2]}), lo = std::min({p[0], p[1], p[2]});
            if (lo >= 188 && hi - lo <= 30) { mask.row(y)[x] = 255; ++total; }
        }
    }
    if (total < 35 || total > 240) return false;

    std::vector<Point> seen, comp;
    for (int y = 2; y < kGrid - 2; ++y) {
        for (int x = 2; x < kGrid - 2; ++x) {
            if (!mask.row(y)[x]) continue;
            seen = {{x, y}}; mask.row(y)[x] = 0;
            for (std::size_t i = 0; i < seen.size(); ++i) {
                for (Point d : std::array{Point{0, -1}, Point{0, 1}, Point{-1, 0}, Point{1, 0}}) {
                    const Point p{seen[i].x + d.x, seen[i].y + d.y};
                    if (!mask.row(p.y)[p.x]) continue;
                    mask.row(p.y)[p.x] = 0; seen.push_back(p);
                }
            }
            if (seen.size() > comp.size()) comp = seen;
        }
    }
    if (comp.size() < 35u || comp.size() * 5u < static_cast<std::size_t>(total) * 4u) return false;

    for (const double ang : {0.0, 0.40, 0.78, 1.18, 1.57, 1.97, 2.36, 2.75}) {
        const double c = std::cos(ang), s = std::sin(ang);
        for (const double flip : {-1.0, 1.0}) {
            const auto proj = [c, s, flip](Point q) { return flip * (q.x * c + q.y * s); };
            const auto perp = [c, s](Point q) { return -q.x * s + q.y * c; };
            double begin = proj(comp.front()), end = begin;
            for (Point q : comp) { begin = std::min(begin, proj(q)); end = std::max(end, proj(q)); }
            if (end - begin < 16.0 || end - begin > 38.0) continue;
            struct Span {
                double lo = 1000.0, hi = -1000.0;
                int count = 0;
                void observe(double v) noexcept { lo = std::min(lo, v); hi = std::max(hi, v); ++count; }
                [[nodiscard]] double w() const noexcept { return hi - lo; }
            };
            Span shaft{}, blade{}, tip{};
            for (Point q : comp) {
                const double t = (proj(q) - begin) / (end - begin), v = perp(q);
                if (t <= 0.18) tip.observe(v);
                if (t >= 0.18 && t <= 0.60) shaft.observe(v);
                if (t >= 0.72) blade.observe(v);
            }
            if (shaft.count < 10 || blade.count < 12 || tip.count < 4 ||
                shaft.w() > 5.5 || tip.w() > 6.5 || blade.w() < 9.0 || blade.w() < shaft.w() * 2.0) {
                continue;
            }
            const double ol = shaft.lo - blade.lo, oright = blade.hi - shaft.hi;
            if (std::max(ol, oright) >= 5.5 && std::min(ol, oright) < 3.5) return true;
        }
    }
    return false;
}

// 移动端无文字纯图标圆形主动作钮外环轮廓与高光校验（拒绝纯平背景随机白斑）。
bool has_action_button_ring_signature(const ImageView& frame, Point center, double scale) noexcept {
    constexpr int kRays = 16;
    const double r_in = 27.0 * scale, r_a = 37.0 * scale, r_b = 43.0 * scale, r_out = 52.0 * scale;
    int ring_hits = 0, hi_hits = 0, in_sum = 0, in_min = 255, in_max = 0;
    for (int i = 0; i < kRays; ++i) {
        const double ang = 2.0 * std::numbers::pi * static_cast<double>(i) / static_cast<double>(kRays);
        const double cx = std::cos(ang), cy = std::sin(ang);
        const auto sample = [&](double r) {
            return luma_at_clamped(frame, center.x + static_cast<int>(std::lround(cx * r)),
                                   center.y + static_cast<int>(std::lround(cy * r)));
        };
        const int li = sample(r_in), la = sample(r_a), lb = sample(r_b), lo = sample(r_out);
        in_sum += li; in_min = std::min(in_min, li); in_max = std::max(in_max, li);
        const int peak = std::max(la, lb);
        const int edge = std::max({std::abs(la - li), std::abs(lb - li), std::abs(la - lo), std::abs(lb - lo)});
        if (edge >= 18) ++ring_hits;
        if (peak >= li + 18 && peak >= 120) ++hi_hits;
    }
    if (in_sum / kRays > 195 || in_max - in_min > 130) return false;
    return ring_hits >= 11 || hi_hits >= 10;
}

enum class AxeCalibrationState : std::uint8_t { Absent = 0, Matched, MismatchOrInvalid };

AxeCalibrationState match_calibrated_axe(const ServiceContext& ctx, const ImageView& glyph, double scale) {
    if (ctx.resolver == nullptr || ctx.resolver->overrides_root().empty() || scale < 0.25 || scale > 4.0) {
        return AxeCalibrationState::Absent;
    }
    const auto path = ctx.resolver->overrides_root() / "images" / "exploration" / "axe_action_mobile_720.png";
    std::error_code ec;
    if (!std::filesystem::exists(path, ec)) return AxeCalibrationState::Absent;
    std::ifstream input(path, std::ios::binary | std::ios::ate);
    if (!input) return AxeCalibrationState::MismatchOrInvalid;
    const auto sz = input.tellg();
    if (sz < 33 || sz > 64 * 1024) return AxeCalibrationState::MismatchOrInvalid;
    input.seekg(0);
    std::vector<std::uint8_t> png(static_cast<std::size_t>(sz));
    if (!input.read(reinterpret_cast<char*>(png.data()), sz) ||
        std::string_view(reinterpret_cast<const char*>(png.data() + 12), 4) != "IHDR" ||
        png[16] || png[17] || png[18] || png[20] || png[21] || png[22] ||
        png[19] < 12 || png[19] > 50 || png[23] < 12 || png[23] > 50) {
        return AxeCalibrationState::MismatchOrInvalid;
    }
    const auto decoded = decode_png_bytes(png.data(), png.size());
    if (!decoded.ok()) return AxeCalibrationState::MismatchOrInvalid;
    const Image gray = to_gray8(decoded.value.view());
    if (patch_gray_std(gray.view()) < 22.0) return AxeCalibrationState::MismatchOrInvalid;
    const Image capture = to_gray8(glyph);
    for (const double adj : {1.0, 0.94, 1.06}) {
        if (ctx.should_stop()) return AxeCalibrationState::MismatchOrInvalid;
        const int w = static_cast<int>(std::lround(static_cast<double>(gray.width()) * scale * adj));
        const int h = static_cast<int>(std::lround(static_cast<double>(gray.height()) * scale * adj));
        if (w < 8 || h < 8 || w > capture.width() || h > capture.height()) continue;
        const Image templ = resize(gray.view(), w, h, InterpMode::Bilinear);
        const MatchResult mr = match_template_best(capture.view(), templ.view(), MatchMethod::CCoeffNormed);
        const int dx = mr.location.x + w / 2 - capture.width() / 2;
        const int dy = mr.location.y + h / 2 - capture.height() / 2;
        if (mr.valid && mr.score >= 0.94 && std::hypot(dx, dy) <= 7.0 * scale) return AxeCalibrationState::Matched;
    }
    return AxeCalibrationState::MismatchOrInvalid;
}

std::optional<OcrHit> find_wheel_keyword_hit(std::span<const OcrHit> hits,
                                             const std::vector<std::string>& keywords) {
    for (const auto& kw : keywords) {
        const std::string kw_lc = common::to_lower_ascii(common::trim_ascii_view(kw));
        if (kw_lc.empty()) continue;
        for (const auto& hit : hits) {
            if (common::to_lower_ascii(common::trim_ascii_view(hit.text)).find(kw_lc) != std::string::npos) {
                return hit;
            }
        }
    }
    return std::nullopt;
}

} // namespace

std::optional<ToolKind> parse_tool_kind(std::string_view text) noexcept {
    const std::string norm = common::to_lower_ascii(common::trim_ascii_view(text));
    if (norm.empty() || norm == "none") return ToolKind::None;
    if (norm == "fishing_rod" || norm == "rod") return ToolKind::FishingRod;
    if (norm == "axe") return ToolKind::Axe;
    if (norm == "bug_net" || norm == "bugnet") return ToolKind::BugNet;
    if (norm == "tongs") return ToolKind::Tongs;
    if (norm == "watering_can" || norm == "wateringcan") return ToolKind::WateringCan;
    if (norm == "shovel") return ToolKind::Shovel;
    if (norm == "custom") return ToolKind::Custom;
    return std::nullopt;
}

ToolService::ToolService() { init_builtin_specs(); }

void ToolService::init_builtin_specs() {
    specs_.clear();
    specs_.reserve(6);
    auto add = [&](ToolKind kind, std::string id, std::string name, std::vector<std::string> kws,
                   std::string slot, std::string tpl, std::vector<double> debounce = {}) {
        ToolWheelSpec s{};
        s.kind = kind; s.id = std::move(id); s.display_name = std::move(name);
        s.ocr_keywords = std::move(kws); s.fallback_point_slot = std::move(slot);
        s.template_key = std::move(tpl); s.equip_debounce_delays_s = std::move(debounce);
        specs_.push_back(std::move(s));
    };
    add(ToolKind::FishingRod, "fishing_rod", "钓竿", {"钓竿", "鱼竿", "釣竿", "魚竿", "fishing rod"},
        "wheel_rod", "fishing/rod_action_icon.png", {0.16, 0.20});
    add(ToolKind::Axe, "axe", "斧头", {"斧头", "斧頭", "矿斧", "axe"},
        {}, "exploration/axe_action_mobile_720.png");
    add(ToolKind::BugNet, "bug_net", "捕虫网", {"捕虫网", "捕蟲網", "虫网", "bug net"},
        {}, "exploration/bug_catch_icon.png");
    add(ToolKind::Tongs, "tongs", "赶海钳", {"赶海钳", "趕海鉗", "夹子", "钳子", "tongs"},
        {}, "exploration/tongs_catch_icon.png");
    add(ToolKind::WateringCan, "watering_can", "水壶", {"水壶", "水壺", "浇水壶", "watering can"}, {}, {});
    add(ToolKind::Shovel, "shovel", "铲子", {"铲子", "鏟子", "shovel"}, {}, {});
}

void ToolService::register_tool_spec(ToolWheelSpec spec) {
    if (spec.id.empty()) spec.id = std::string(tool_kind_to_string(spec.kind));
    if (spec.display_name.empty()) spec.display_name = spec.id;
    for (auto& cur : specs_) {
        if ((spec.kind != ToolKind::Custom && cur.kind == spec.kind) ||
            (spec.kind == ToolKind::Custom && cur.kind == ToolKind::Custom && cur.id == spec.id)) {
            cur = std::move(spec);
            return;
        }
    }
    specs_.push_back(std::move(spec));
}

const ToolWheelSpec* ToolService::find_spec(ToolKind kind, std::string_view custom_id) const noexcept {
    for (const auto& s : specs_) if (s.kind == kind && (kind != ToolKind::Custom || custom_id.empty() || s.id == custom_id)) return &s;
    return nullptr;
}
const ToolWheelSpec* ToolService::find_spec_by_id(std::string_view id) const noexcept {
    if (id.empty()) return nullptr;
    for (const auto& s : specs_) if (s.id == id) return &s;
    return nullptr;
}
Result<bool> ToolService::load_catch_templates(const ResourceResolver& resolver) { return internal_catch_detector_.load_from_resolver(resolver); }

Result<bool> ToolService::load_templates(const ResourceResolver& resolver) {
    bool loaded_any = false;
    std::string rod_err;
    if (const auto rod_path = resolver.resolve_image("fishing/rod_action_icon.png"); rod_path.has_value()) {
        if (auto img = load_png_file(*rod_path); img.ok()) {
            set_rod_template(img.value, resolver.resolve_image_scale_factor("fishing/rod_action_icon.png"));
            loaded_any = true;
        } else rod_err = "加载 rod_action_icon.png 失败: " + img.error;
    }
    // 分段独立加载：钓竿资源缺失/损坏不短路夹子与捕虫网黄标模板。
    const auto catch_res = load_catch_templates(resolver);
    if (catch_res.ok() && catch_res.value) loaded_any = true;
    if (loaded_any) return Result<bool>::success(true);
    if (!rod_err.empty()) return Result<bool>::failure(ErrorCode::EnvResourceMissing, std::move(rod_err));
    return catch_res;
}

void ToolService::set_rod_template(const Image& img, double tpl_scale) {
    rod_gray_ = img.empty() ? Image{} : to_gray8(img.view());
    rod_tpl_scale_ = (std::isfinite(tpl_scale) && tpl_scale > 0.0) ? tpl_scale : 1.0;
}
void ToolService::set_tongs_template(const Image& bgra) { internal_catch_detector_.set_tongs_template(bgra); }
void ToolService::set_bug_net_template(const Image& bgra) { internal_catch_detector_.set_bug_net_template(bgra); }
void ToolService::reset_cache() noexcept { frame_cache_ = FrameToolCache{}; }
void ToolService::reset_diagnostics() noexcept {
    rod_probe_calls_ = 0; axe_probe_calls_ = 0; yellow_candidate_extract_calls_ = 0;
}

void ToolService::ensure_frame_cache(const perception::FramePerception& fp) noexcept {
    if (!fp.has_frame() || fp.frame_id() == 0u) {
        frame_cache_ = FrameToolCache{};
        return;
    }
    const ImageView& f = fp.frame();
    const bool same = frame_cache_.valid && fp.cached_tool().has_value() &&
                      frame_cache_.frame_id == fp.frame_id() && frame_cache_.data_ptr == f.data() &&
                      frame_cache_.width == f.width() && frame_cache_.height == f.height() &&
                      frame_cache_.stride == f.stride();
    if (!same) {
        frame_cache_ = FrameToolCache{};
        frame_cache_.frame_id = fp.frame_id(); frame_cache_.data_ptr = f.data();
        frame_cache_.width = f.width(); frame_cache_.height = f.height(); frame_cache_.stride = f.stride();
        frame_cache_.valid = true;
    }
}

void ToolService::sync_tool_perception_slot(perception::FramePerception& fp) {
    perception::ToolPerception slot = fp.cached_tool().value_or(perception::ToolPerception{});
    if (frame_cache_.rod_computed) {
        slot.rod_equipped = frame_cache_.rod_equipped;
        if (!frame_cache_.catch_slot_updated && frame_cache_.rod_score > slot.match_score) {
            slot.match_score = frame_cache_.rod_score;
        }
    }
    if (frame_cache_.axe_computed) slot.axe_ready = frame_cache_.axe_ready;
    if (frame_cache_.catch_slot_updated) {
        slot.catch_icon_visible = (frame_cache_.tongs_hit.has_value() || frame_cache_.bug_hit.has_value());
        slot.match_score = frame_cache_.best_catch_score;
        slot.action_pt = frame_cache_.best_catch_pt;
    }
    if (!fp.cached_tool().has_value()) {
        (void)fp.get_or_compute_tool([&slot]() { return slot; });
    } else {
        fp.store_tool(std::move(slot));
    }
}

double ToolService::match_rod_template_score(const ImageView& frame, const CoordMapper& mapper) const {
    if (rod_gray_.empty() || frame.empty()) return 0.0;
    const Rect roi = mapper.roi("rod_action").clamped(frame.width(), frame.height());
    if (roi.empty()) return 0.0;
    const Image crop = to_gray8(frame.subview(roi));
    if (patch_gray_std(crop.view()) < 12.0) return 0.0;
    const double s = std::max(0.25, mapper.scale() * rod_tpl_scale_);
    double best = 0.0;
    for (const double mult : {1.0, 1.15, 1.22, 1.08, 0.90}) {
        const double eff = s * mult;
        const int tw = std::max(6, static_cast<int>(std::lround(static_cast<double>(rod_gray_.width()) * eff)));
        const int th = std::max(6, static_cast<int>(std::lround(static_cast<double>(rod_gray_.height()) * eff)));
        if (crop.width() < tw || crop.height() < th) continue;
        const Image tpl = (tw == rod_gray_.width() && th == rod_gray_.height())
                              ? rod_gray_
                              : resize(rod_gray_.view(), tw, th, eff < 1.0 ? InterpMode::Area : InterpMode::Bilinear);
        const MatchResult mr = match_template_best(crop.view(), tpl.view(), MatchMethod::CCoeffNormed);
        if (mr.valid && std::isfinite(mr.score) && mr.score > best) {
            best = mr.score;
            if (best >= kRodCcThreshold) return best;
        }
    }
    return best;
}

bool ToolService::probe_rod_equipped(const ServiceContext& ctx, perception::FramePerception& fp) {
    if (!fp.has_frame() || ctx.mapper == nullptr) return false;
    ensure_frame_cache(fp);
    if (frame_cache_.valid && frame_cache_.rod_computed) {
        (void)fp.get_or_compute_tool([]() { return perception::ToolPerception{}; });
        return frame_cache_.rod_equipped;
    }
    ++rod_probe_calls_;
    bool equipped = false;
    double score = 0.0;
    if (ctx.is_rod_equipped) {
        equipped = ctx.is_rod_equipped(fp.frame(), *ctx.mapper);
        score = equipped ? 1.0 : 0.0;
    } else if (!rod_gray_.empty()) {
        score = match_rod_template_score(fp.frame(), *ctx.mapper);
        equipped = (score >= kRodCcThreshold);
    }
    frame_cache_.rod_computed = true;
    frame_cache_.rod_equipped = equipped;
    frame_cache_.rod_score = score;
    sync_tool_perception_slot(fp);
    return equipped;
}

bool ToolService::probe_axe_ready(const ServiceContext& ctx, perception::FramePerception& fp) {
    using namespace std::literals;
    if (!fp.has_frame() || ctx.mapper == nullptr || ctx.should_stop()) return false;
    ensure_frame_cache(fp);
    if (frame_cache_.valid && frame_cache_.axe_computed) {
        (void)fp.get_or_compute_tool([]() { return perception::ToolPerception{}; });
        return frame_cache_.axe_ready;
    }
    ++axe_probe_calls_;
    const ImageView& frame = fp.frame();
    const CoordMapper& mapper = *ctx.mapper;
    auto finish = [&](bool ready) {
        frame_cache_.axe_computed = true;
        frame_cache_.axe_ready = ready;
        sync_tool_perception_slot(fp);
        return ready;
    };
    if ((frame.channels() != 3 && frame.channels() != 4) || frame.stride() / frame.channels() < frame.width() ||
        mapper.frame_width() != frame.width() || mapper.frame_height() != frame.height()) {
        return finish(false);
    }
    const Point action = mapper.point("cast_button"), wheel = mapper.point("tool_wheel");
    const Rect safe = mapper.safe_rect();
    const double scale = mapper.scale();
    const Rect rod = mapper.roi("rod_action").clamped(frame.width(), frame.height());
    const Rect wheel_c = centered_rect(wheel, std::max(3, static_cast<int>(std::lround(22.0 * scale))));
    if (!rect_inside(centered_rect(action, 1), safe) || !rect_inside(centered_rect(wheel, 1), safe) ||
        rod.empty() || !rect_inside(wheel_c, rod)) {
        return finish(false);
    }
    if ((ctx.is_rod_equipped || !rod_gray_.empty()) && probe_rod_equipped(ctx, fp)) return finish(false);

    const Rect action_roi = centered_rect(action, std::max(15, static_cast<int>(std::lround(62.0 * scale))));
    const Rect centered_glyph = centered_rect(action, std::max(12, static_cast<int>(std::lround(35.0 * scale))));
    if (!rect_inside(action_roi, safe) || !rect_inside(action_roi, Rect{0, 0, frame.width(), frame.height()})) {
        return finish(false);
    }

    bool action_label = false, tool_label = false, any_other_text = false;
    if (ctx.ocr.valid()) {
        if (const auto ocr_res = fp.get_ocr_roi(ctx.ocr, action_roi); ocr_res.ok()) {
            for (const OcrHit& hit : ocr_res.value) {
                if (!std::isfinite(hit.score) || hit.score < 0.89 || !rect_inside(hit.box, action_roi) ||
                    static_cast<double>(hit.box.w) < 6.0 * scale || static_cast<double>(hit.box.h) < 6.0 * scale ||
                    static_cast<double>(hit.box.w) > 121.0 * scale || static_cast<double>(hit.box.h) > 44.0 * scale) {
                    continue;
                }
                const std::string text = common::to_lower_ascii(common::trim_ascii_view(hit.text));
                if (text.empty()) continue;
                if (is_one_of(text, std::array{"钓竿"sv, "魚竿"sv, "鱼竿"sv, "釣竿"sv, "抛竿"sv, "拋竿"sv,
                                               "铲子"sv, "鏟子"sv, "捕虫网"sv, "捕蟲網"sv,
                                               "fishing rod"sv, "shovel"sv, "bug net"sv, "cast line"sv})) {
                    return finish(false);
                }
                const bool is_act = is_one_of(
                    text, std::array{"砍树"sv, "砍樹"sv, "挥斧"sv, "揮斧"sv, "伐木"sv, "chop tree"sv, "swing axe"sv});
                const bool sep = hit.box.y >= centered_glyph.bottom() || hit.box.bottom() <= centered_glyph.y;
                const bool is_tl = sep && is_one_of(text, std::array{"斧头"sv, "斧頭"sv, "axe"sv});
                action_label = action_label || is_act;
                tool_label = tool_label || is_tl;
                if (!is_act && !is_tl) any_other_text = true;
            }
        }
    }
    if (ctx.should_stop()) return finish(false);
    const ImageView glyph = frame.subview(centered_glyph);
    if (action_label || (tool_label && has_axe_geometry(glyph))) return finish(true);

    const AxeCalibrationState cal = match_calibrated_axe(ctx, glyph, scale);
    if (cal != AxeCalibrationState::Absent) return finish(cal == AxeCalibrationState::Matched && !ctx.should_stop());
    if (!any_other_text && !tool_label) {
        const Image gray_glyph = to_gray8(glyph);
        if (patch_gray_std(gray_glyph.view()) >= 18.0 &&
            has_action_button_ring_signature(frame, action, scale) && has_axe_geometry(glyph)) {
            return finish(!ctx.should_stop());
        }
    }
    return finish(false);
}

const std::vector<Rect>& ToolService::extract_yellow_candidates(const ServiceContext& ctx,
                                                                perception::FramePerception& fp) {
    static const std::vector<Rect> kEmpty;
    if (!fp.has_frame()) return kEmpty;
    ensure_frame_cache(fp);
    if (frame_cache_.valid && frame_cache_.yellow_candidates_computed) return frame_cache_.yellow_candidates;
    ++yellow_candidate_extract_calls_;
    frame_cache_.yellow_candidates = coastal::TongsCatchDetector::extract_yellow_candidates(fp.frame(), ctx.mapper);
    frame_cache_.yellow_candidates_computed = true;
    sync_tool_perception_slot(fp);
    return frame_cache_.yellow_candidates;
}

std::optional<YellowCatchDetection> ToolService::detect_yellow_catch_with_candidates(
    const ServiceContext& ctx,
    perception::FramePerception& fp,
    ToolKind kind,
    const std::vector<Rect>& candidates) {
    if (!fp.has_frame() || (kind != ToolKind::Tongs && kind != ToolKind::BugNet)) return std::nullopt;
    ensure_frame_cache(fp);
    const bool is_tongs = (kind == ToolKind::Tongs);
    if (frame_cache_.valid && (is_tongs ? frame_cache_.tongs_computed : frame_cache_.bug_net_computed)) {
        (void)fp.get_or_compute_tool([]() { return perception::ToolPerception{}; });
        return is_tongs ? frame_cache_.tongs_hit : frame_cache_.bug_hit;
    }

    std::optional<YellowCatchDetection> detected;
    if (!candidates.empty()) {
        const coastal::TongsCatchDetector* det = nullptr;
        if (ctx.tongs_detector != nullptr &&
            (is_tongs ? ctx.tongs_detector->tongs_ready() : ctx.tongs_detector->bug_net_ready())) {
            det = ctx.tongs_detector;
        } else if (is_tongs ? internal_catch_detector_.tongs_ready() : internal_catch_detector_.bug_net_ready()) {
            det = &internal_catch_detector_;
        }
        if (det != nullptr) {
            const auto hit = is_tongs ? det->detect_tongs(fp.frame(), ctx.mapper, &candidates)
                                      : det->detect_bug_net(fp.frame(), ctx.mapper, &candidates);
            if (hit.has_value()) {
                detected = YellowCatchDetection{kind, hit->center, hit->candidate_box, hit->score, hit->matched_scale};
            }
        } else if (ctx.yellow_catch != nullptr && ctx.mapper != nullptr &&
                   (is_tongs ? ctx.yellow_catch->has_tongs_template() : ctx.yellow_catch->has_bug_template())) {
            const auto hit = is_tongs ? ctx.yellow_catch->detect_tongs(fp.frame(), *ctx.mapper, &candidates)
                                      : ctx.yellow_catch->detect_bug(fp.frame(), *ctx.mapper, &candidates);
            if (hit.has_value()) {
                detected = YellowCatchDetection{kind, hit->center, hit->box, hit->score, hit->scale};
            }
        }
    }

    (is_tongs ? frame_cache_.tongs_computed : frame_cache_.bug_net_computed) = true;
    (is_tongs ? frame_cache_.tongs_hit : frame_cache_.bug_hit) = detected;
    frame_cache_.catch_slot_updated = true;
    if (detected.has_value() && detected->score >= frame_cache_.best_catch_score) {
        frame_cache_.best_catch_score = detected->score;
        frame_cache_.best_catch_pt = detected->center;
    }
    sync_tool_perception_slot(fp);
    return detected;
}

std::optional<YellowCatchDetection> ToolService::detect_yellow_catch(const ServiceContext& ctx,
                                                                     perception::FramePerception& fp,
                                                                     ToolKind kind) {
    if (!fp.has_frame() || (kind != ToolKind::Tongs && kind != ToolKind::BugNet)) return std::nullopt;
    ensure_frame_cache(fp);
    const bool is_tongs = (kind == ToolKind::Tongs);
    if (frame_cache_.valid && (is_tongs ? frame_cache_.tongs_computed : frame_cache_.bug_net_computed)) {
        (void)fp.get_or_compute_tool([]() { return perception::ToolPerception{}; });
        return is_tongs ? frame_cache_.tongs_hit : frame_cache_.bug_hit;
    }
    return detect_yellow_catch_with_candidates(ctx, fp, kind, extract_yellow_candidates(ctx, fp));
}

YellowCatchFrameResult ToolService::detect_tongs_and_bug_net(const ServiceContext& ctx,
                                                             perception::FramePerception& fp,
                                                             bool check_tongs,
                                                             bool check_bug_net) {
    YellowCatchFrameResult out{};
    if (!fp.has_frame()) return out;
    out.shared_candidates = extract_yellow_candidates(ctx, fp);
    if (check_tongs) out.tongs = detect_yellow_catch_with_candidates(ctx, fp, ToolKind::Tongs, out.shared_candidates);
    if (check_bug_net) {
        out.bug_net = detect_yellow_catch_with_candidates(ctx, fp, ToolKind::BugNet, out.shared_candidates);
    }
    return out;
}

ToolHealthVerdict ToolService::evaluate_tool_health_texts(const std::vector<std::string>& texts,
                                                          const perception::UiLexicon& lexicon) const {
    if (const auto hit = lexicon.find_first_match(texts, perception::LexiconCategory::ToolBroken); hit.has_value()) {
        return {ToolHealthIssue::ToolBroken, ErrorCode::GuardToolBroken, std::string(*hit),
                "检测到工具耐久损坏提示（命中「" + std::string(*hit) + "」），立即停机保护"};
    }
    if (const auto hit = lexicon.find_first_match(texts, perception::LexiconCategory::NoBait); hit.has_value()) {
        return {ToolHealthIssue::BaitExhausted, ErrorCode::GuardBaitExhausted, std::string(*hit),
                "检测到鱼饵耗尽提示（命中「" + std::string(*hit) + "」），立即停机保护"};
    }
    return {};
}

ToolHealthVerdict ToolService::probe_tool_health(const ServiceContext& ctx,
                                                 perception::FramePerception& fp,
                                                 const std::optional<Rect>& custom_roi) {
    if (!fp.has_frame() || !ctx.ocr.valid()) return {};
    const Rect roi = custom_roi.has_value()
                         ? *custom_roi
                         : (ctx.mapper != nullptr ? ctx.mapper->roi("center_toast")
                                                  : Rect{0, 0, fp.frame().width(), fp.frame().height()});
    const auto ocr_res = fp.get_ocr_roi(ctx.ocr, roi);
    if (!ocr_res.ok() || ocr_res.value.empty()) return {};
    return evaluate_tool_health_texts(perception::extract_ocr_texts(ocr_res.value), ctx.active_lexicon());
}

Result<void> ToolService::check_tool_health(const ServiceContext& ctx,
                                            perception::FramePerception& fp,
                                            const std::optional<Rect>& custom_roi) {
    const ToolHealthVerdict v = probe_tool_health(ctx, fp, custom_roi);
    return v.should_stop() ? Result<void>::failure(v.error_code, v.reason) : Result<void>::success();
}

bool ToolService::evaluate_spec_equipped(const ServiceContext& ctx,
                                         perception::FramePerception& fp,
                                         const ToolWheelSpec& spec,
                                         bool& out_has_probe) {
    if (spec.custom_equipped_probe) { out_has_probe = true; return spec.custom_equipped_probe(ctx, fp); }
    if (spec.kind == ToolKind::FishingRod && (ctx.is_rod_equipped || !rod_gray_.empty())) {
        out_has_probe = true;
        return probe_rod_equipped(ctx, fp);
    }
    if (spec.kind == ToolKind::Axe) { out_has_probe = true; return probe_axe_ready(ctx, fp); }
    out_has_probe = false;
    return false;
}

ToolSwitchResult ToolService::set_tool_equipped(ServiceContext& ctx,
                                                perception::FramePerception& fp,
                                                ToolKind kind,
                                                bool want_equipped,
                                                const GuardPolicy& policy,
                                                std::string_view custom_id) {
    const ToolWheelSpec* spec = find_spec(kind, custom_id);
    if (spec == nullptr) {
        return {kind, std::string(custom_id), want_equipped, false, ToolSwitchStatus::SpecNotFound,
                ErrorCode::TaskInvalidConfig, 0, false, false, 0.0,
                "未注册工具规格: " + std::string(tool_kind_to_string(kind))};
    }
    return set_tool_equipped(ctx, fp, *spec, want_equipped, policy);
}

ToolSwitchResult ToolService::set_tool_equipped(ServiceContext& ctx,
                                                perception::FramePerception& fp,
                                                const ToolWheelSpec& spec,
                                                bool want_equipped,
                                                const GuardPolicy& policy) {
    ToolSwitchResult res{};
    res.kind = spec.kind; res.spec_id = spec.id; res.want_equipped = want_equipped;
    auto finish = [&](ToolSwitchStatus st, ErrorCode ec, std::string msg, bool inv = false) {
        if (inv) { fp.invalidate(); reset_cache(); }
        res.status = st; res.error_code = ec; res.message = std::move(msg);
        return res;
    };
    if (ctx.mapper == nullptr) {
        return finish(ToolSwitchStatus::MissingDependency, ErrorCode::EnvRuntimeUnavailable, "缺少 CoordMapper");
    }

    Image owned_initial;
    perception::FramePerception local_initial_fp;
    perception::FramePerception* active_fp = &fp;
    if (!fp.has_frame()) {
        auto cap = ctx.capture_into_perception(local_initial_fp);
        if (!cap.ok()) return finish(ToolSwitchStatus::CaptureFailed, cap.code, cap.error);
        owned_initial = std::move(cap.value);
        active_fp = &local_initial_fp;
    }

    bool has_probe = false;
    const bool init_eq = evaluate_spec_equipped(ctx, *active_fp, spec, has_probe);
    if (has_probe && init_eq == want_equipped) {
        res.equipped_after = want_equipped;
        return finish(ToolSwitchStatus::AlreadyInDesiredState, ErrorCode::None,
                      want_equipped ? ("已装备「" + spec.display_name + "」，无需展开轮盘")
                                    : ("当前未持有「" + spec.display_name + "」，无需收起"));
    }

    // 严格策略门控：砍树（allow_tool_wheel=false）或高危期严禁展开工具轮盘。
    if (!policy.can_open_tool_wheel()) {
        res.equipped_after = init_eq;
        ctx.emit_warn("策略禁止打开工具轮盘，拒绝切换「" + spec.display_name + "」");
        return finish(ToolSwitchStatus::PolicyDenied, ErrorCode::TaskPreconditionFailed, "策略禁止打开工具轮盘");
    }
    if (ctx.should_stop()) return finish(ToolSwitchStatus::Stopped, ErrorCode::TaskCancelled, "已收到停止信号");
    if (ctx.touch == nullptr || !ctx.clock.valid() || !ctx.capture_frame) {
        ctx.emit_warn("缺少触控/时钟/抓帧依赖，拒绝盲点工具轮盘以防误触「星湾」");
        return finish(ToolSwitchStatus::MissingDependency, ErrorCode::EnvRuntimeUnavailable, "缺少执行依赖");
    }

    // 装备前短间隔防抖复核：避免钓获/收竿动画单帧误判而白开工具轮盘。
    Image debounced_img;
    if (want_equipped && has_probe && !spec.equip_debounce_delays_s.empty()) {
        for (const double delay_s : spec.equip_debounce_delays_s) {
            if (!common::sleep_interruptible(&ctx.clock, delay_s, [&ctx]() { return ctx.should_stop(); })) {
                return finish(ToolSwitchStatus::Stopped, ErrorCode::TaskCancelled, "工具防抖复核中断");
            }
            perception::FramePerception recheck_fp;
            auto rc = ctx.capture_into_perception(recheck_fp);
            if (!rc.ok()) continue;
            debounced_img = std::move(rc.value);
            bool dummy = false;
            if (evaluate_spec_equipped(ctx, recheck_fp, spec, dummy) == want_equipped) {
                reset_cache();
                if (fp.has_frame()) {
                    perception::ToolPerception slot = fp.cached_tool().value_or(perception::ToolPerception{});
                    if (spec.kind == ToolKind::FishingRod) slot.rod_equipped = want_equipped;
                    else if (spec.kind == ToolKind::Axe) slot.axe_ready = want_equipped;
                    fp.store_tool(std::move(slot));
                }
                res.equipped_after = want_equipped;
                return finish(ToolSwitchStatus::AlreadyInDesiredState, ErrorCode::None,
                              "防抖复核确认已持有「" + spec.display_name + "」，跳过展开轮盘");
            }
        }
    }

    const CoordMapper& mapper = *ctx.mapper;
    const Point wheel_pt = mapper.point("tool_wheel");
    const Rect panel_roi = mapper.map_roi({Anchor::TopRight, -320.0, 40.0, 150.0, 220.0});
    const Rect bar_roi = mapper.map_roi({Anchor::TopRight, -400.0, 10.0, 310.0, 630.0});
    Image before_gray = to_gray8((!debounced_img.empty() ? debounced_img.view() : active_fp->frame()).subview(panel_roi));

    const int max_attempts = std::clamp(spec.max_attempts, 1, 4);
    const double diff_thr = (std::isfinite(spec.expand_diff_threshold) && spec.expand_diff_threshold > 0.0)
                                ? spec.expand_diff_threshold : 18.0;
    std::optional<Point> fallback_pt;
    if (!spec.fallback_point_slot.empty() && mapper.has_point(spec.fallback_point_slot)) {
        fallback_pt = mapper.point(spec.fallback_point_slot);
    } else if (spec.fallback_point_spec.has_value()) {
        fallback_pt = mapper.map_point(*spec.fallback_point_spec);
    }

    policy.prepare_touch_safely(ctx.touch);
    bool last_touch_failed = false;
    for (int attempt = 1; attempt <= max_attempts; ++attempt) {
        if (ctx.should_stop()) return finish(ToolSwitchStatus::Stopped, ErrorCode::TaskCancelled, "工具切换中断", true);
        res.attempts = attempt;
        if (attempt > 1) {
            perception::FramePerception pre_fp;
            if (auto bc = ctx.capture_into_perception(pre_fp); bc.ok()) {
                bool dummy = false;
                if (has_probe && evaluate_spec_equipped(ctx, pre_fp, spec, dummy) == want_equipped) {
                    res.equipped_after = want_equipped;
                    return finish(ToolSwitchStatus::Switched, ErrorCode::None, "重试前已到达目标状态", true);
                }
                before_gray = to_gray8(bc.value.view().subview(panel_roi));
            }
        }

        // 移动端短点 tool_wheel 仅触发空手交互，必须长按 ~0.65s 展开微弧工具栏。
        const bool hold_ok = common::hold_click_action(
            ctx.touch, &ctx.clock, wheel_pt.x, wheel_pt.y, spec.hold_duration_s,
            [&ctx]() { return ctx.should_stop(); });
        if (!hold_ok) {
            if (ctx.should_stop()) return finish(ToolSwitchStatus::Stopped, ErrorCode::TaskCancelled, "长按工具轮盘中断", true);
            last_touch_failed = true;
            ctx.emit_warn("长按工具轮盘触控注入失败");
            continue;
        }
        if (!common::sleep_interruptible(&ctx.clock, spec.expand_settle_s, [&ctx]() { return ctx.should_stop(); })) {
            return finish(ToolSwitchStatus::Stopped, ErrorCode::TaskCancelled, "展开工具栏等待中断", true);
        }

        perception::FramePerception wheel_fp;
        auto wc = ctx.capture_into_perception(wheel_fp);
        if (!wc.ok()) return finish(ToolSwitchStatus::CaptureFailed, wc.code, "打开工具栏后截屏失败", true);
        bool dummy = false;
        if (has_probe && evaluate_spec_equipped(ctx, wheel_fp, spec, dummy) == want_equipped) {
            res.equipped_after = want_equipped;
            return finish(ToolSwitchStatus::Switched, ErrorCode::None, "已到达目标工具状态", true);
        }

        Point target_pt{};
        bool ocr_found = false;
        if (ctx.ocr.valid() && !spec.ocr_keywords.empty()) {
            if (const auto ocr_res = wheel_fp.get_ocr_roi(ctx.ocr, bar_roi); ocr_res.ok()) {
                if (const auto hit = find_wheel_keyword_hit(ocr_res.value, spec.ocr_keywords);
                    hit.has_value() && !hit->box.empty()) {
                    target_pt = hit->box.center();
                    ocr_found = true;
                }
            }
        }

        const Image after_gray = to_gray8(wc.value.view().subview(panel_roi));
        double diff = 0.0;
        if (!before_gray.empty() && before_gray.width() == after_gray.width() &&
            before_gray.height() == after_gray.height()) {
            diff = mean_absdiff_gray(before_gray.view(), after_gray.view());
        }
        res.last_expand_diff = diff;

        if (!ocr_found && (diff < diff_thr || !fallback_pt.has_value())) {
            ctx.emit_warn("未确认工具栏展开（帧差=" + std::to_string(static_cast<int>(std::lround(diff))) +
                          "），拒绝盲点以防误触「星湾」");
            before_gray = after_gray;
            continue;
        }

        if (!ocr_found) target_pt = *fallback_pt;
        res.wheel_opened = true;
        res.used_ocr_hit = ocr_found;
        if (!ctx.touch->click(target_pt.x, target_pt.y)) {
            last_touch_failed = true;
            ctx.emit_warn("点击工具槽位触控注入失败");
            continue;
        }
        last_touch_failed = false;
        const double settle_s = want_equipped ? spec.post_click_equip_settle_s : spec.post_click_stow_settle_s;
        if (!common::sleep_interruptible(&ctx.clock, settle_s, [&ctx]() { return ctx.should_stop(); })) {
            return finish(ToolSwitchStatus::Stopped, ErrorCode::TaskCancelled, "点击工具槽位后中断", true);
        }

        if (!has_probe || !(want_equipped ? spec.verify_after_equip : spec.verify_after_stow)) {
            res.equipped_after = want_equipped;
            return finish(ToolSwitchStatus::Switched, ErrorCode::None,
                          (want_equipped ? "已完成装备「" : "已完成收起「") + spec.display_name + "」", true);
        }
        perception::FramePerception post_fp;
        if (auto after_cap = ctx.capture_into_perception(post_fp); after_cap.ok()) {
            bool post_has_probe = false;
            const bool post_eq = evaluate_spec_equipped(ctx, post_fp, spec, post_has_probe);
            if (post_eq == want_equipped) {
                res.equipped_after = want_equipped;
                return finish(ToolSwitchStatus::Switched, ErrorCode::None,
                              (want_equipped ? "已复核装备「" : "已复核收起「") + spec.display_name + "」", true);
            }
            res.equipped_after = post_eq;
        }
    }

    if (last_touch_failed) {
        return finish(ToolSwitchStatus::TouchInjectFailed, ErrorCode::EnvRuntimeUnavailable,
                      "工具轮盘触控注入失败", true);
    }
    if (!res.wheel_opened) {
        return finish(ToolSwitchStatus::WheelExpandUnconfirmed, ErrorCode::TaskPreconditionFailed,
                      "多次长按仍未确认工具栏展开，拒绝盲点防误触「星湾」", true);
    }
    return finish(ToolSwitchStatus::PostCheckUnconfirmed, ErrorCode::TaskTimeout,
                  "点击工具槽位后未能确认到达目标状态", true);
}

} // namespace petit::services
