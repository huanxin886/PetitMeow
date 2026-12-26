#include "petit/harvest_toast_ocr.hpp"

#include <algorithm>
#include <atomic>
#include <cctype>
#include <chrono>
#include <cmath>

#include "petit/common/runtime/telemetry.hpp"
#include "petit/common/text/ascii_str.hpp"
#include "petit/json_lite.hpp"
#include "petit/resource_resolver.hpp"

namespace petit {

namespace {

bool contains_ci(std::string_view haystack, std::string_view needle_lower) {
    return common::to_lower_ascii(haystack).find(needle_lower) != std::string::npos;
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

bool HarvestToastOcr::is_radiant_text(std::string_view text) {
    if (text.empty()) return false;
    return text.find("焕彩") != std::string_view::npos ||
           text.find("煥彩") != std::string_view::npos ||
           text.find("焕采") != std::string_view::npos ||
           text.find("换彩个体") != std::string_view::npos ||
           text.find("炫彩个体") != std::string_view::npos ||
           text.find("【换彩") != std::string_view::npos ||
           text.find("（换彩") != std::string_view::npos ||
           text.find("焕发了新光彩") != std::string_view::npos ||
           contains_ci(text, "radiant");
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
        if (fallback_raw.empty()) {
            fallback_raw = compact;
            fallback_radiant = row_radiant;
            fallback_new = row_new;
        }
        if (catalog_.empty()) continue;

        for (const std::string& cand : {compact, spaced}) {
            const auto m = catalog_.match(cand, kind_hint);
            if (m.matched) {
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
    if (ctx.frames != nullptr && ctx.ocr != nullptr && ctx.mapper != nullptr && !ctx.should_stop()) {
        auto cap = ctx.frames->capture();
        if (cap.ok()) {
            return observe_pickup_result(ctx, cap.value.view(), pickup_tag_text, kind_hint, session_id);
        }
    }
    return observe_pickup_result(ctx, ImageView{}, pickup_tag_text, kind_hint, session_id);
}

std::optional<HarvestObservation> HarvestToastOcr::observe_pickup_result(TaskContext& ctx,
                                                                         const ImageView& frame,
                                                                         std::string_view pickup_tag_text,
                                                                         std::string_view kind_hint,
                                                                         std::string_view session_id) {
    if (!catalog_attempted_ && catalog_.empty() && ctx.resolver != nullptr) {
        (void)load_default_catalog(*ctx.resolver);
    }

    std::optional<HarvestObservation> obs;

    // 1. 优先复用已有拾取标签文本做 0 成本目录匹配
    const std::string trimmed_tag = common::trim_ascii(pickup_tag_text);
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

    // 2. 若标签未命中且存在有效帧与 OCR，按需对左侧 Toast ROI 执行单次识别
    if (!obs.has_value() && ctx.ocr != nullptr && ctx.mapper != nullptr && !frame.empty() && !ctx.should_stop()) {
        const Rect roi = toast_stack_roi(*ctx.mapper);
        if (!roi.empty()) {
            const double scale = std::max(0.25, ctx.mapper->scale());
            if (!is_friend_catch_toast(frame, *ctx.mapper, 411.0)) {
                const auto hits = ctx.ocr->recognize(frame, roi);
                obs = parse_ocr_hits(hits, kind_hint, "toast", scale);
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
