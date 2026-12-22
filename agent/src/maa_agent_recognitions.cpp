#include "petit/h3_pipeline_leaves.hpp"
#include "petit/maa_agent_adapters.hpp"
#include "petit/maa_agent_runtime.hpp"

#include <algorithm>
#include <cmath>
#include <cstdint>
#include <filesystem>
#include <iterator>
#include <memory>
#include <mutex>
#include <optional>
#include <string>
#include <string_view>
#include <utility>
#include <vector>

#include "petit/common/runtime/task_profile.hpp"
#include "petit/common/text/ascii_str.hpp"
#include "petit/common/text/utf8.hpp"
#include "petit/json_lite.hpp"
#include "petit/perception/lexicon/ui_lexicon.hpp"
#include "petit/perception/ocr/ocr_utils.hpp"
#include "petit/png_loader.hpp"
#include "petit/services/overlay_guard.hpp"
#include "tasks/routine/open_meteors_internal.hpp"
#include "tasks/routine/routine_common.hpp"

namespace petit::agent_rt {

namespace {

// 读取 MaaImageBuffer 为连续 BGR24 帧（空图或不受支持通道直接返回空图）。
Image decode_maa_image_bgr(const MaaApiTable& api, const MaaImageBuffer* image) {
    if (!image || !api.ImageBufferIsEmpty || api.ImageBufferIsEmpty(image)) return {};
    const int32_t w = api.ImageBufferWidth(image);
    const int32_t h = api.ImageBufferHeight(image);
    const int32_t c = api.ImageBufferChannels(image);
    const auto* raw = static_cast<const std::uint8_t*>(api.ImageBufferGetRawData(image));
    if (!raw || w <= 0 || h <= 0 || (c != 1 && c != 3 && c != 4)) return {};
    Image img = Image::from_raw(raw, w, h, c);
    return (img.channels() != 3) ? to_bgr24(img.view()) : img;
}

template <typename T, typename Tag, typename LoaderFn>
std::shared_ptr<const T> cached_by_fingerprint(const std::string& fp, LoaderFn&& loader) {
    static std::mutex g_mtx;
    static std::string g_fp;
    static std::shared_ptr<const T> g_val;
    {
        std::lock_guard<std::mutex> lk(g_mtx);
        if (g_val != nullptr && g_fp == fp) return g_val;
    }
    std::shared_ptr<const T> loaded = loader();
    {
        std::lock_guard<std::mutex> lk(g_mtx);
        g_fp = fp;
        g_val = loaded;
    }
    return loaded;
}

std::string file_fingerprint_token(const std::optional<std::filesystem::path>& path) {
    if (!path.has_value() || path->empty()) return "-";
    std::error_code ec;
    const auto sz = std::filesystem::file_size(*path, ec);
    const auto sz_val = ec ? static_cast<std::uintmax_t>(0) : sz;
    ec.clear();
    const auto mt = std::filesystem::last_write_time(*path, ec);
    const auto mt_val = ec ? 0LL : static_cast<long long>(mt.time_since_epoch().count());
    return path->string() + "#" + std::to_string(sz_val) + "#" + std::to_string(mt_val);
}

// 基于运行期安全区、黑边探测与校准 profile 指纹缓存构造当前帧 CoordMapper（与 ActionSession 同源）。
CoordMapper build_reco_mapper(const AgentRuntime& rt, const ImageView& frame_bgr) {
    const int w = frame_bgr.width();
    const int h = frame_bgr.height();
    const Insets scaled = CoordMapper::scale_safe_insets(rt.safe_insets, w, h, rt.safe_insets_ref_short_side);
    const Insets eff = CoordMapper::has_visible_central_content(frame_bgr)
                           ? CoordMapper::detect_pillarbox_insets(frame_bgr, scaled)
                           : scaled;
    const auto profile_paths = rt.resolver.profile_layer_paths(w, h);
    if (profile_paths.empty()) {
        return CoordMapper(w, h, eff);
    }
    std::string fp = std::to_string(w) + "x" + std::to_string(h) + "|" +
                     std::to_string(eff.left) + "," + std::to_string(eff.top) + "," +
                     std::to_string(eff.right) + "," + std::to_string(eff.bottom);
    for (const auto& p : profile_paths) {
        fp += "|" + file_fingerprint_token(p);
    }
    struct RecoMapperTag {};
    auto cached = cached_by_fingerprint<CoordMapper, RecoMapperTag>(fp, [&]() {
        auto m = std::make_shared<CoordMapper>(w, h, eff);
        if (const auto res = m->load_profiles(rt.resolver); !res.ok()) {
            rt.log_stderr("PetitReco 加载校准 profile 失败: " + res.error);
        }
        return m;
    });
    return *cached;
}

// 复用 MaaOcrProvider 逻辑构造当前 CustomRecognition 回调期轻量 OCR 提供器。
MaaOcrProvider make_reco_ocr_provider(const MaaApiTable& api, MaaContext* context) {
    MaaTasker* tasker = (context != nullptr && api.ContextGetTasker != nullptr)
                            ? api.ContextGetTasker(context)
                            : nullptr;
    return MaaOcrProvider(api, context, tasker);
}

struct ClaimVisionCacheTag {};
std::shared_ptr<const ClaimVision> get_cached_claim_vision(const ResourceResolver& resolver) {
    const std::string fp = file_fingerprint_token(resolver.resolve_image("ui/gift_badge.png")) + "|" +
                           file_fingerprint_token(resolver.resolve_image("ui/phone_mail.png")) + "|" +
                           file_fingerprint_token(resolver.resolve_image("ui/phone_settings.png"));
    return cached_by_fingerprint<ClaimVision, ClaimVisionCacheTag>(fp, [&]() {
        auto cv = std::make_shared<ClaimVision>();
        (void)cv->load_from_resolver(resolver);
        return cv;
    });
}

struct CachedMeteorTemplates {
    Image flying;
    Image drifting;
};

struct MeteorTplCacheTag {};
std::shared_ptr<const CachedMeteorTemplates> get_cached_meteor_templates(const ResourceResolver& resolver) {
    const auto fly_path = resolver.resolve_image("ui/meteor_flying.png");
    const auto dri_path = resolver.resolve_image("ui/meteor_drifting.png");
    const std::string fp = file_fingerprint_token(fly_path) + "|" + file_fingerprint_token(dri_path);
    return cached_by_fingerprint<CachedMeteorTemplates, MeteorTplCacheTag>(fp, [&]() {
        auto tpls = std::make_shared<CachedMeteorTemplates>();
        if (fly_path.has_value()) {
            if (auto img = load_png_file(*fly_path); img.ok() && !img.value.empty()) tpls->flying = std::move(img.value);
        }
        if (dri_path.has_value()) {
            if (auto img = load_png_file(*dri_path); img.ok() && !img.value.empty()) tpls->drifting = std::move(img.value);
        }
        return tpls;
    });
}

struct GiftBadgeRoutineConfig {
    common::Rect720 fp_cards_roi{140, 100, 1030, 610};
    common::Rect720 fp_jump_up_roi{1130, 140, 125, 110};
    common::Rect720 fp_jump_down_roi{1130, 585, 125, 120};
    common::Point720 fp_jump_up_pt{1176.0, 185.0};
    common::Point720 fp_jump_down_pt{1176.0, 638.0};
    double fp_badge_thr = 0.56;
    common::Rect720 enc_content_gift_roi{60, 82, 1165, 526};
    common::Rect720 enc_group_gift_roi{1100, 82, 130, 540};
};

struct GiftBadgeCfgCacheTag {};
std::shared_ptr<const GiftBadgeRoutineConfig> load_gift_badge_routine_config(const ResourceResolver* resolver) {
    static const auto kDef = std::make_shared<const GiftBadgeRoutineConfig>();
    if (resolver == nullptr) return kDef;
    const std::string fp = common::TaskProfile::layer_fingerprint(resolver, "task_profiles/routine.json");
    return cached_by_fingerprint<GiftBadgeRoutineConfig, GiftBadgeCfgCacheTag>(fp, [&]() {
        const auto prof = common::TaskProfile::load(resolver, "task_profiles/routine.json");
        const auto fp_sec = prof.root().section("claim_footprints");
        const auto enc_sec = prof.root().section("claim_encyclopedia");
        auto cfg = std::make_shared<GiftBadgeRoutineConfig>();
        cfg->fp_cards_roi = fp_sec.read_rect720("cards_roi", 140, 100, 1030, 610);
        cfg->fp_jump_up_roi = fp_sec.read_rect720("jump_up_roi", 1130, 140, 125, 110);
        cfg->fp_jump_down_roi = fp_sec.read_rect720("jump_down_roi", 1130, 585, 125, 120);
        cfg->fp_jump_up_pt = fp_sec.read_point720("jump_up_pt", 1176.0, 185.0);
        cfg->fp_jump_down_pt = fp_sec.read_point720("jump_down_pt", 1176.0, 638.0);
        cfg->fp_badge_thr = fp_sec.read_double("badge_thr", 0.56, 0.25, 0.99);
        cfg->enc_content_gift_roi = enc_sec.read_rect720("content_gift_roi", 60, 82, 1165, 526);
        cfg->enc_group_gift_roi = enc_sec.read_rect720("group_gift_roi", 1100, 82, 130, 540);
        return cfg;
    });
}

std::optional<Rect> parse_optional_roi_720(const JsonValue& obj, const CoordMapper& mapper, int fw, int fh) {
    const auto* rv = obj.find("roi_720");
    if (rv == nullptr || !rv->is_array() || rv->as_array().size() < 4u) return std::nullopt;
    const auto& arr = rv->as_array();
    for (std::size_t i = 0; i < 4u; ++i) {
        if (!arr[i].is_number()) return std::nullopt;
    }
    const double x = arr[0].as_double(), y = arr[1].as_double();
    const double w = arr[2].as_double(), h = arr[3].as_double();
    if (!std::isfinite(x) || !std::isfinite(y) || !std::isfinite(w) || !std::isfinite(h) || w <= 0.0 || h <= 0.0) {
        return std::nullopt;
    }
    const Rect mapped = mapper.map_720(x, y, w, h).clamped(fw, fh);
    return mapped.empty() ? std::nullopt : std::optional<Rect>(mapped);
}

std::vector<std::string> parse_extra_forbid(const JsonValue& obj) {
    std::vector<std::string> out;
    const auto* fv = obj.find("extra_forbid");
    if (fv == nullptr || !fv->is_array()) return out;
    for (const auto& item : fv->as_array()) {
        if (!item.is_string()) continue;
        const std::string s = common::trim_ascii(item.as_string());
        if (!s.empty()) out.push_back(s);
    }
    return out;
}

bool contains_extra_forbid(std::string_view text, const std::vector<std::string>& extra_forbid) noexcept {
    return !text.empty() && !extra_forbid.empty() && common::contains_any(text, extra_forbid);
}

Rect centered_box(const Point& pt, int half_w, int half_h, int fw, int fh) {
    const int hw = std::max(4, half_w);
    const int hh = std::max(4, half_h);
    return Rect{pt.x - hw, pt.y - hh, hw * 2, hh * 2}.clamped(fw, fh);
}

JsonValue parse_param_object(std::string_view param_json) {
    if (common::is_whitespace_only(param_json)) return JsonValue::object();
    auto parsed = parse_json(param_json);
    return (parsed.ok() && parsed.value.is_object()) ? std::move(parsed.value) : JsonValue::object();
}

RecoEvalResult make_hit(const Rect& box, const JsonValue& detail) {
    return RecoEvalResult{true, box, detail.dump()};
}

bool has_payment_or_exit_risk_in_texts(const std::vector<std::string>& texts,
                                       const std::vector<std::string>& extra_forbid) {
    if (texts.empty()) return false;
    const auto& lexicon = perception::UiLexicon::instance();
    if (lexicon.has_payment_or_forbid_risk(texts) ||
        lexicon.has_exit_forbid(texts) ||
        lexicon.contains_any(texts, perception::LexiconCategory::BattlePassPayForbid)) {
        return true;
    }
    for (const auto& t : texts) {
        if (contains_extra_forbid(t, extra_forbid)) return true;
    }
    return false;
}

template <typename EvalFn>
MaaBool run_reco_adapter(const char* label,
                         const MaaImageBuffer* image,
                         void* trans_arg,
                         MaaRect* out_box,
                         MaaStringBuffer* out_detail,
                         EvalFn&& eval_fn) {
    const auto* rt = static_cast<const AgentRuntime*>(trans_arg);
    if (!rt || !rt->api) return 0;
    try {
        const Image frame = decode_maa_image_bgr(*rt->api, image);
        if (frame.empty()) return 0;
        const RecoEvalResult res = eval_fn(*rt, frame.view());
        if (!res.hit) return 0;
        if (out_box != nullptr) {
            *out_box = MaaRect{res.box.x, res.box.y, res.box.w, res.box.h};
        }
        if (out_detail != nullptr && rt->api->StringBufferSet != nullptr && !res.detail_json.empty()) {
            (void)rt->api->StringBufferSet(out_detail, res.detail_json.c_str());
        }
        return 1;
    } catch (const std::exception& e) {
        rt->log_stderr(std::string(label) + " 异常: " + e.what());
        return 0;
    } catch (...) {
        rt->log_stderr(std::string(label) + " 未知异常");
        return 0;
    }
}

MaaBool MAA_CALL reco_safe_claim_button(MaaContext* context, MaaTaskId, const char*, const char*,
                                        const char* param, const MaaImageBuffer* image, const MaaRect* roi,
                                        void* trans_arg, MaaRect* out_box, MaaStringBuffer* out_detail) {
    return run_reco_adapter("PetitSafeClaimButtonReco", image, trans_arg, out_box, out_detail,
                            [&](const AgentRuntime& rt, const ImageView& fv) {
                                routine::sync_claim_vision_from_resolver(&rt.resolver);
                                const CoordMapper mapper = build_reco_mapper(rt, fv);
                                MaaOcrProvider ocr = make_reco_ocr_provider(*rt.api, context);
                                const auto cv = get_cached_claim_vision(rt.resolver);
                                std::optional<Rect> node_roi;
                                if (roi != nullptr && roi->width > 0 && roi->height > 0) {
                                    node_roi = Rect{roi->x, roi->y, roi->width, roi->height};
                                }
                                return eval_safe_claim_button_reco(
                                    fv, mapper, context != nullptr ? static_cast<IOcrProvider*>(&ocr) : nullptr,
                                    cv.get(), safe_sv(param), node_roi.has_value() ? &(*node_roi) : nullptr);
                            });
}

MaaBool MAA_CALL reco_gift_badge(MaaContext*, MaaTaskId, const char*, const char*,
                                 const char* param, const MaaImageBuffer* image, const MaaRect*,
                                 void* trans_arg, MaaRect* out_box, MaaStringBuffer* out_detail) {
    return run_reco_adapter("PetitGiftBadgeReco", image, trans_arg, out_box, out_detail,
                            [&](const AgentRuntime& rt, const ImageView& fv) {
                                const CoordMapper mapper = build_reco_mapper(rt, fv);
                                const auto cv = get_cached_claim_vision(rt.resolver);
                                return eval_gift_badge_reco(fv, mapper, *cv, &rt.resolver, safe_sv(param));
                            });
}

MaaBool MAA_CALL reco_meteor_item(MaaContext*, MaaTaskId, const char*, const char*,
                                  const char* param, const MaaImageBuffer* image, const MaaRect*,
                                  void* trans_arg, MaaRect* out_box, MaaStringBuffer* out_detail) {
    return run_reco_adapter("PetitMeteorItemReco", image, trans_arg, out_box, out_detail,
                            [&](const AgentRuntime& rt, const ImageView& fv) {
                                const auto tpls = get_cached_meteor_templates(rt.resolver);
                                const ImageView fly_v = tpls->flying.empty() ? ImageView{} : tpls->flying.view();
                                const ImageView dri_v = tpls->drifting.empty() ? ImageView{} : tpls->drifting.view();
                                return eval_meteor_item_reco(
                                    fv, fly_v.empty() ? nullptr : &fly_v, dri_v.empty() ? nullptr : &dri_v,
                                    &rt.resolver, safe_sv(param));
                            });
}

const RecognitionReg kRecognitions[] = {
    {"PetitSafeClaimButtonReco", reco_safe_claim_button},
    {"PetitGiftBadgeReco", reco_gift_badge},
    {"PetitMeteorItemReco", reco_meteor_item},
};

} // namespace

RecoEvalResult eval_safe_claim_button_reco(const ImageView& frame_bgr,
                                           const CoordMapper& mapper,
                                           IOcrProvider* ocr,
                                           const ClaimVision* claim_vision,
                                           std::string_view param_json,
                                           const Rect* node_roi) {
    if (frame_bgr.empty() || frame_bgr.channels() < 3) return {};
    const JsonValue param = parse_param_object(param_json);
    std::string mode = "safe_claim";
    if (const auto* mv = param.find("mode"); mv != nullptr && mv->is_string()) {
        if (const std::string t = common::to_lower_ascii(common::trim_ascii(mv->as_string())); !t.empty()) mode = t;
    }
    const int fw = frame_bgr.width(), fh = frame_bgr.height();
    const auto roi_override = parse_optional_roi_720(param, mapper, fw, fh);
    const auto extra_forbid = parse_extra_forbid(param);
    const double s = std::max(0.25, mapper.scale());
    const auto& lexicon = perception::UiLexicon::instance();

    if (mode == "safe_claim") {
        if (ocr == nullptr) return {};
        const Rect search_roi =
            roi_override.has_value()
                ? *roi_override
                : ((node_roi != nullptr && !node_roi->empty())
                       ? node_roi->clamped(fw, fh)
                       : Rect{0, 0, fw, fh});
        if (search_roi.empty()) return {};

        // 风险上下文扫描区按竖版卡片安全边距外扩（钳位整帧），防 roi_720 裁掉按钮上方的标题/价格氪金词。
        const int dx_tol = std::max(60, static_cast<int>(std::lround(200.0 * s)));
        const int dy_up_tol = std::max(48, static_cast<int>(std::lround(150.0 * s)));
        const int dy_down_tol = std::max(28, static_cast<int>(std::lround(80.0 * s)));
        const Rect context_roi = Rect{
            search_roi.x - dx_tol,
            search_roi.y - dy_up_tol,
            search_roi.w + 2 * dx_tol,
            search_roi.h + dy_up_tol + dy_down_tol,
        }.clamped(fw, fh);
        const auto hits = ocr->recognize(frame_bgr, context_roi);

        std::optional<OcrHit> chosen;
        int chosen_tier = -1;
        for (const auto& h : hits) {
            if (h.text.empty() || h.box.empty() || !ClaimVision::is_safe_claim_text(h.text)) continue;
            const Point hc = h.box.center();
            // 仅候选中心落入目标 search_roi 内的按钮才参与竞选，但风险词检查覆盖整个外扩卡片邻域。
            if (hc.x < search_roi.x || hc.x > search_roi.right() ||
                hc.y < search_roi.y || hc.y > search_roi.bottom()) {
                continue;
            }
            if (ClaimVision::is_forbidden_claim_text(h.text) || contains_extra_forbid(h.text, extra_forbid)) continue;

            std::vector<std::string> card_texts{h.text};
            bool card_forbidden = false;
            for (const auto& other : hits) {
                if (other.text.empty()) continue;
                const int dy = hc.y - other.box.center().y; // >0 表示 other 在按钮上方（卡片标题/价格常见区）
                const bool y_near = other.box.empty() || (dy >= -dy_down_tol && dy <= dy_up_tol);
                const bool x_near = other.box.empty() ||
                                    std::abs(other.box.center().x - hc.x) <= dx_tol ||
                                    (other.box.right() >= h.box.x - dx_tol && other.box.x <= h.box.right() + dx_tol);
                if (!y_near || !x_near) continue;
                if (ClaimVision::is_forbidden_claim_text(other.text) ||
                    contains_extra_forbid(other.text, extra_forbid)) {
                    card_forbidden = true;
                    break;
                }
                card_texts.push_back(other.text);
            }
            if (card_forbidden || has_payment_or_exit_risk_in_texts(card_texts, extra_forbid)) continue;

            // 优先级：一键/全部领取 (3) > 紧致按钮短词 <=4 字 (2) > 较长描述文本 5..6 字 (1)。
            const std::string trimmed = common::trim_ascii(h.text);
            const std::size_t cp_len = common::utf8_codepoint_count(trimmed);
            const bool is_bulk =
                (trimmed.find("一键") != std::string::npos || trimmed.find("全部") != std::string::npos);
            const int tier = is_bulk ? 3 : (cp_len <= 4u ? 2 : 1);
            if (!chosen.has_value() || tier > chosen_tier || (tier == chosen_tier && h.score > chosen->score)) {
                chosen = h;
                chosen_tier = tier;
            }
        }
        if (!chosen.has_value()) return {};
        JsonValue d = JsonValue::object();
        d.set("mode", "safe_claim");
        d.set("text", chosen->text);
        d.set("score", chosen->score);
        d.set("safe", true);
        return make_hit(chosen->box.clamped(fw, fh), d);
    }

    if (mode == "reward_popup") {
        if (ocr == nullptr) return {};
        const auto prompt_hits = roi_override.has_value()
                                     ? ocr->recognize(frame_bgr, *roi_override)
                                     : ocr->recognize(frame_bgr, mapper.roi("reward_prompt").clamped(fw, fh));
        const auto title_hits = roi_override.has_value()
                                    ? std::vector<OcrHit>{}
                                    : ocr->recognize(frame_bgr, mapper.roi("reward_title").clamped(fw, fh));
        const bool matched_prompt = ClaimVision::is_reward_popup_prompt(prompt_hits);
        const bool matched_title =
            ClaimVision::is_reward_popup_title(title_hits) || ClaimVision::is_reward_popup_title(prompt_hits);
        if (!matched_prompt && !matched_title) return {};

        std::vector<std::string> texts;
        for (const auto& h : prompt_hits) if (!h.text.empty()) texts.push_back(h.text);
        for (const auto& h : title_hits) if (!h.text.empty()) texts.push_back(h.text);
        // 无论是否传 roi_override，命中领奖提示后一律强制复核 blocking_modal 与 center_dialog，
        // 严防双卡月卡/季卡或窄 ROI 漏扫付费/退出弹窗。
        for (const auto& h : ocr->recognize(frame_bgr, mapper.roi("blocking_modal").clamped(fw, fh))) {
            if (!h.text.empty()) texts.push_back(h.text);
        }
        for (const auto& h : ocr->recognize(frame_bgr, mapper.roi("center_dialog").clamped(fw, fh))) {
            if (!h.text.empty()) texts.push_back(h.text);
        }
        if (has_payment_or_exit_risk_in_texts(texts, extra_forbid)) return {};

        const int half = std::max(12, static_cast<int>(std::lround(24.0 * s)));
        JsonValue d = JsonValue::object();
        d.set("mode", "reward_popup");
        d.set("matched_prompt", matched_prompt);
        d.set("matched_title", matched_title);
        d.set("safe", true);
        return make_hit(centered_box(services::reward_safe_blank_point(mapper), half, half, fw, fh), d);
    }

    if (mode == "world_hud") {
        if (ocr == nullptr) return {};
        // 使用右锚定 top_right_hud，兼容 20:9 / 21:9 无黑边超宽屏。
        const Rect hud_roi = roi_override.value_or(mapper.roi("top_right_hud").clamped(fw, fh));
        if (hud_roi.empty()) return {};
        const auto hits = ocr->recognize(frame_bgr, hud_roi);
        const auto texts = perception::extract_ocr_texts(hits);
        if (!lexicon.is_top_right_hud(texts, /*reject_blocking=*/true)) return {};
        for (const auto& t : texts) {
            if (contains_extra_forbid(t, extra_forbid)) return {};
        }
        Rect hit_box = hud_roi;
        std::string matched;
        for (const auto& h : hits) {
            if (lexicon.contains_any(h.text, perception::LexiconCategory::TopRightHud)) {
                matched = h.text;
                if (!h.box.empty()) hit_box = h.box.clamped(fw, fh);
                break;
            }
        }
        JsonValue d = JsonValue::object();
        d.set("mode", "world_hud");
        d.set("matched", matched);
        return make_hit(hit_box, d);
    }

    if (mode == "phone_open") {
        if (claim_vision != nullptr) {
            if (const auto pt = claim_vision->find_phone_mail(frame_bgr, mapper, 0.74); pt.has_value()) {
                const int half = std::max(14, static_cast<int>(std::lround(24.0 * s)));
                JsonValue d = JsonValue::object();
                d.set("mode", "phone_open");
                d.set("source", "template_phone_mail");
                return make_hit(centered_box(*pt, half, half, fw, fh), d);
            }
        }
        if (ocr == nullptr) return {};
        const Rect apps_roi = roi_override.value_or(mapper.roi("phone_apps").clamped(fw, fh));
        if (apps_roi.empty()) return {};
        const auto hits = ocr->recognize(frame_bgr, apps_roi);
        if (hits.empty()) return {};
        // 与 L2 PhoneMenuService 一致：命中左侧备忘录追踪排除词或左边缘截断「备忘录」立即否决。
        if (lexicon.contains_any(perception::extract_ocr_texts(hits),
                                 perception::LexiconCategory::PhoneMenuTrackerExclude)) {
            return {};
        }
        const int left_clip_max_x = apps_roi.x + std::max(8, static_cast<int>(std::lround(18.0 * s)));
        const int min_app_icon_x = apps_roi.x + std::max(12, static_cast<int>(std::lround(28.0 * s)));
        std::vector<std::string> inner_texts;
        const OcrHit* matched_hit = nullptr;
        for (const auto& h : hits) {
            if (h.text.empty()) continue;
            if (!h.box.empty() && h.box.x <= left_clip_max_x && h.text.find("备忘录") != std::string::npos) {
                return {};
            }
            if (h.box.empty() || h.box.x >= min_app_icon_x) {
                inner_texts.push_back(h.text);
                if (matched_hit == nullptr && lexicon.contains_any(h.text, perception::LexiconCategory::PhoneMenuApps)) {
                    matched_hit = &h;
                }
            }
        }
        if (!lexicon.contains_any(inner_texts, perception::LexiconCategory::PhoneMenuApps)) return {};
        JsonValue d = JsonValue::object();
        d.set("mode", "phone_open");
        d.set("source", "ocr_phone_apps");
        if (matched_hit != nullptr) d.set("matched", matched_hit->text);
        const Rect box = (matched_hit != nullptr && !matched_hit->box.empty()) ? matched_hit->box.clamped(fw, fh) : apps_roi;
        return make_hit(box, d);
    }

    return {};
}

RecoEvalResult eval_gift_badge_reco(const ImageView& frame_bgr,
                                    const CoordMapper& mapper,
                                    const ClaimVision& claim_vision,
                                    const ResourceResolver* resolver,
                                    std::string_view param_json) {
    if (frame_bgr.empty() || frame_bgr.channels() < 3) return {};
    const JsonValue param = parse_param_object(param_json);
    std::string mode;
    if (const auto* mv = param.find("mode"); mv != nullptr && mv->is_string()) {
        mode = common::to_lower_ascii(common::trim_ascii(mv->as_string()));
    }
    if (mode.empty()) return {};

    const int fw = frame_bgr.width(), fh = frame_bgr.height();
    const auto cfg = load_gift_badge_routine_config(resolver);
    const auto roi_override = parse_optional_roi_720(param, mapper, fw, fh);
    const double s = std::max(0.25, mapper.scale());
    auto map_r720 = [&](const common::Rect720& r) { return mapper.map_720(r.x, r.y, r.w, r.h).clamped(fw, fh); };

    if (mode == "footprint_daily") {
        const Rect roi = roi_override.value_or(mapper.map_720(830.0, 385.0, 425.0, 265.0).clamped(fw, fh));
        const DailyRewardReadyStatus ready = claim_vision.inspect_daily_reward_ready(frame_bgr, roi, s, cfg->fp_badge_thr);
        if (!ready.is_ready()) return {};
        const int half = std::max(14, static_cast<int>(std::lround(24.0 * s)));
        JsonValue d = JsonValue::object();
        d.set("mode", "footprint_daily");
        d.set("badge_score", ready.badge_score);
        d.set("yellow_bubble_pixels", ready.yellow_bubble_pixels);
        return make_hit(centered_box(*ready.click_point, half, half, fw, fh), d);
    }

    if (mode == "footprint_badge") {
        const Rect roi = roi_override.value_or(map_r720(cfg->fp_cards_roi));
        if (roi.empty()) return {};
        if (const auto cards = ClaimVision::find_footprints_yellow_cards(frame_bgr, roi, s); !cards.empty()) {
            JsonValue d = JsonValue::object();
            d.set("mode", "footprint_badge");
            d.set("source", "yellow_card");
            d.set("count", static_cast<int>(cards.size()));
            return make_hit(cards.front().clamped(fw, fh), d);
        }
        if (const auto badges = claim_vision.find_gift_badges(frame_bgr, roi, s, cfg->fp_badge_thr); !badges.empty()) {
            JsonValue d = JsonValue::object();
            d.set("mode", "footprint_badge");
            d.set("source", "gift_badge");
            d.set("score", badges.front().score);
            d.set("count", static_cast<int>(badges.size()));
            return make_hit(badges.front().box.clamped(fw, fh), d);
        }
        if (roi_override.has_value() &&
            ClaimVision::has_footprints_tab_gift_badge(&claim_vision, frame_bgr, roi, s, cfg->fp_badge_thr)) {
            JsonValue d = JsonValue::object();
            d.set("mode", "footprint_badge");
            d.set("source", "tab_gift_badge");
            return make_hit(roi, d);
        }
        return {};
    }

    if (mode == "footprint_arrow") {
        auto has_arrow_cue = [&](const Rect& r) {
            return ClaimVision::has_orange_jump_arrow(frame_bgr, r, s) ||
                   ClaimVision::has_footprints_tab_gift_badge(&claim_vision, frame_bgr, r, s, cfg->fp_badge_thr);
        };
        if (roi_override.has_value()) {
            if (!has_arrow_cue(*roi_override)) return {};
            JsonValue d = JsonValue::object();
            d.set("mode", "footprint_arrow");
            d.set("direction", "custom");
            return make_hit(*roi_override, d);
        }
        const int half = std::max(14, static_cast<int>(std::lround(24.0 * s)));
        const struct {
            const char* dir;
            Rect roi;
            common::Point720 pt;
        } kDirs[2] = {
            {"down", map_r720(cfg->fp_jump_down_roi), cfg->fp_jump_down_pt},
            {"up", map_r720(cfg->fp_jump_up_roi), cfg->fp_jump_up_pt},
        };
        for (const auto& item : kDirs) {
            if (!has_arrow_cue(item.roi)) continue;
            JsonValue d = JsonValue::object();
            d.set("mode", "footprint_arrow");
            d.set("direction", item.dir);
            return make_hit(centered_box(mapper.map_pt_720(item.pt.x, item.pt.y), half, half, fw, fh), d);
        }
        return {};
    }

    if (mode == "encyclopedia_group") {
        const Rect roi = roi_override.value_or(map_r720(cfg->enc_group_gift_roi));
        if (roi.empty()) return {};
        const auto groups = claim_vision.find_encyclopedia_group_gifts(frame_bgr, roi, s, 0.72);
        if (groups.empty()) return {};
        JsonValue d = JsonValue::object();
        d.set("mode", "encyclopedia_group");
        d.set("score", groups.front().score);
        d.set("count", static_cast<int>(groups.size()));
        return make_hit(groups.front().box.clamped(fw, fh), d);
    }

    if (mode == "encyclopedia_badge") {
        const Rect roi = roi_override.value_or(map_r720(cfg->enc_content_gift_roi));
        if (roi.empty()) return {};
        double thr = ClaimVision::kGiftBadgeCcThreshold;
        if (const auto* tv = param.find("threshold"); tv != nullptr && tv->is_number()) {
            thr = std::clamp(tv->as_double(thr), 0.30, 0.99);
        }
        const auto badges = claim_vision.find_gift_badges(frame_bgr, roi, s, thr);
        if (badges.empty()) return {};
        JsonValue d = JsonValue::object();
        d.set("mode", "encyclopedia_badge");
        d.set("score", badges.front().score);
        d.set("count", static_cast<int>(badges.size()));
        return make_hit(badges.front().box.clamped(fw, fh), d);
    }

    return {};
}

RecoEvalResult eval_meteor_item_reco(const ImageView& frame_bgr,
                                     const ImageView* flying_tpl,
                                     const ImageView* drifting_tpl,
                                     const ResourceResolver* resolver,
                                     std::string_view param_json) {
    if (frame_bgr.empty() || frame_bgr.channels() < 3) return {};
    const JsonValue param = parse_param_object(param_json);
    const OpenMeteorsConfig cfg = OpenMeteorsConfig::from_json(param);
    const auto mp = open_meteors_detail::load_open_meteors_profile(resolver);

    double sx = 1.0, sy = 1.0;
    open_meteors_detail::compute_frame_scales(frame_bgr, sx, sy);
    const auto candidates = open_meteors_detail::detect_meteors_in_grid(
        frame_bgr, flying_tpl, drifting_tpl, cfg.meteor_types, sx, sy, mp.match_thr, mp.bag_grid_roi);
    if (candidates.empty()) return {};

    const MeteorCandidate& first = candidates.front();
    const int hw = std::max(14, static_cast<int>(std::lround(24.0 * sx)));
    const int hh = std::max(14, static_cast<int>(std::lround(24.0 * sy)));
    JsonValue d = JsonValue::object();
    d.set("kind", first.kind == MeteorKind::Flying ? "flying" : "drifting");
    d.set("score", first.score);
    d.set("count", static_cast<int>(candidates.size()));
    return make_hit(centered_box(first.center, hw, hh, frame_bgr.width(), frame_bgr.height()), d);
}

const RecognitionReg* get_registered_recognitions(std::size_t& out_count) {
    out_count = std::size(kRecognitions);
    return kRecognitions;
}

} // namespace petit::agent_rt
