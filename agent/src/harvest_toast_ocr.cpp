#include "petit/harvest_toast_ocr.hpp"

#include <algorithm>
#include <cctype>
#include <cmath>

#include "petit/json_lite.hpp"
#include "petit/resource_resolver.hpp"

namespace petit {

namespace {

std::string trim_ws(std::string_view sv) {
    while (!sv.empty() && (sv.front() == ' ' || sv.front() == '\t' || sv.front() == '\r' || sv.front() == '\n')) {
        sv.remove_prefix(1);
    }
    while (!sv.empty() && (sv.back() == ' ' || sv.back() == '\t' || sv.back() == '\r' || sv.back() == '\n')) {
        sv.remove_suffix(1);
    }
    return std::string(sv);
}

std::string to_lower_ascii(std::string_view sv) {
    std::string out;
    out.reserve(sv.size());
    for (char c : sv) {
        out.push_back(static_cast<char>(std::tolower(static_cast<unsigned char>(c))));
    }
    return out;
}

bool contains_ci(std::string_view haystack, std::string_view needle_lower) {
    return to_lower_ascii(haystack).find(needle_lower) != std::string::npos;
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

std::optional<HarvestObservation> HarvestToastOcr::parse_ocr_hits(const std::vector<OcrHit>& hits,
                                                                  std::string_view kind_hint,
                                                                  std::string_view source) const {
    struct RowItem {
        int cy = 0;
        int bx = 0;
        std::string text;
    };
    std::vector<std::vector<RowItem>> rows;
    for (const auto& h : hits) {
        const std::string t = trim_ws(h.text);
        if (t.empty() || h.score < cfg_.min_ocr_score) continue;
        const int cy = h.box.y + h.box.h / 2;
        bool placed = false;
        for (auto& grp : rows) {
            if (std::abs(grp.front().cy - cy) <= 20) {
                grp.push_back(RowItem{cy, h.box.x, t});
                placed = true;
                break;
            }
        }
        if (!placed) {
            rows.push_back({RowItem{cy, h.box.x, t}});
        }
    }
    if (rows.empty()) return std::nullopt;

    // 按行中心从下到上优先（最新 Toast 位于叠层底部）
    std::sort(rows.begin(), rows.end(), [](const auto& a, const auto& b) {
        return a.front().cy > b.front().cy;
    });

    std::string fallback_raw;
    bool fallback_radiant = false;
    bool fallback_new = false;

    for (auto& grp : rows) {
        std::sort(grp.begin(), grp.end(), [](const RowItem& a, const RowItem& b) {
            return a.bx < b.bx;
        });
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
    const std::string trimmed_tag = trim_ws(pickup_tag_text);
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
    const std::string trimmed_tag = trim_ws(pickup_tag_text);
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
            const auto hits = ctx.ocr->recognize(frame, roi);
            obs = parse_ocr_hits(hits, kind_hint, "toast");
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

void HarvestToastOcr::emit_harvest_metric(TaskContext& ctx,
                                          const HarvestObservation& obs,
                                          std::string_view session_id) {
    if (!ctx.log) return;
    JsonValue obj = JsonValue::object();
    obj.set("phase", std::string("harvest_item"));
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
    ctx.emit_log(std::string("@@PETIT:METRIC@@ ") + obj.dump());
}

} // namespace petit
