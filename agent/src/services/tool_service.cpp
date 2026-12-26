#include "petit/services/tool_service.hpp"

#include <algorithm>
#include <cmath>
#include <span>
#include <utility>

#include "petit/common/input/touch_actions.hpp"
#include "petit/common/runtime/op_tracer.hpp"
#include "petit/common/runtime/timing.hpp"
#include "petit/common/text/ascii_str.hpp"
#include "petit/perception/ocr/ocr_utils.hpp"
#include "petit/png_loader.hpp"

namespace petit::services {

namespace {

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
    {
        // 斧头支持砍树开局经 GuardPolicy::woodcutting_startup() 切斧：
        // 优先 OCR 查「镐斧/斧头/斧」，展开帧差 >= 18.0 时回退点击右侧微弧槽位 (-260, 288) 并强复核 2 次。
        ToolWheelSpec axe{};
        axe.kind = ToolKind::Axe;
        axe.id = "axe";
        axe.display_name = "镐斧";
        axe.ocr_keywords = {"镐斧", "鎬斧", "斧头", "斧頭", "矿斧", "axe", "斧"};
        axe.fallback_point_spec = PointSpec{Anchor::TopRight, -260.0, 288.0};
        axe.template_key = "exploration/axe_action_mobile_720.png";
        axe.post_click_equip_settle_s = 0.80;
        axe.verify_after_equip = true;
        axe.post_click_verify_polls = 2;
        axe.post_click_verify_interval_s = 0.40;
        axe.equip_debounce_delays_s = {0.15, 0.15};
        specs_.push_back(std::move(axe));
    }
    add(ToolKind::BugNet, "bug_net", "捕虫网", {"捕虫网", "捕蟲網", "虫网", "bug net"},
        {}, "exploration/bug_catch_icon.png");
    {
        // 赶海钳：实机移动端 PaddleOCR 常将「赶海钳」识成简繁混合「赶海鉗」，优先匹配「赶海/海钳」全变体，
        // 展开帧差 >= 18.0 时回退点击右侧第 3 槽微弧中心 TopRight(-240, 214)（幂等装备，安全防误触「星湾」）。
        ToolWheelSpec tongs{};
        tongs.kind = ToolKind::Tongs;
        tongs.id = "tongs";
        tongs.display_name = "赶海钳";
        tongs.ocr_keywords = {"赶海钳", "趕海鉗", "赶海鉗", "赶海", "趕海", "海钳", "海鉗", "夹子", "钳子", "tongs"};
        tongs.fallback_point_spec = PointSpec{Anchor::TopRight, -240.0, 214.0};
        tongs.template_key = "exploration/tongs_catch_icon.png";
        specs_.push_back(std::move(tongs));
    }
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
    const perception::FramePerception::FrameKey key = fp.frame_key();
    const bool same = frame_cache_.valid && fp.cached_tool().has_value() && frame_cache_.key == key;
    if (!same) {
        frame_cache_ = FrameToolCache{};
        frame_cache_.key = key;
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
                                                std::string_view custom_id,
                                                Image* out_final_frame) {
    const ToolWheelSpec* spec = find_spec(kind, custom_id);
    if (spec == nullptr) {
        return {kind, std::string(custom_id), want_equipped, false, ToolSwitchStatus::SpecNotFound,
                ErrorCode::TaskInvalidConfig, 0, false, false, 0.0,
                "未注册工具规格: " + std::string(tool_kind_to_string(kind))};
    }
    return set_tool_equipped(ctx, fp, *spec, want_equipped, policy, out_final_frame);
}

ToolSwitchResult ToolService::set_tool_equipped(ServiceContext& ctx,
                                                perception::FramePerception& fp,
                                                const ToolWheelSpec& spec,
                                                bool want_equipped,
                                                const GuardPolicy& policy,
                                                Image* out_final_frame) {
    PETIT_OP_SPAN(common::OpCategory::ToolSwitch, "tool_switch");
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
        if (out_final_frame != nullptr && !owned_initial.empty()) {
            *out_final_frame = std::move(owned_initial);
        }
        res.equipped_after = want_equipped;
        return finish(ToolSwitchStatus::AlreadyInDesiredState, ErrorCode::None,
                      want_equipped ? ("已装备「" + spec.display_name + "」，无需展开轮盘")
                                    : ("当前未持有「" + spec.display_name + "」，无需收起"));
    }

    // 严格策略门控：砍树运行期（allow_tool_wheel=false）或高危期严禁展开工具轮盘。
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

    // 装备前短间隔防抖复核：避免停步模糊或收竿动画单帧误判而白开工具轮盘。
    Image debounced_img;
    if (want_equipped && has_probe && !spec.equip_debounce_delays_s.empty()) {
        if (policy.release_joystick_before_act && policy.release_joystick) {
            policy.release_joystick();
        }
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
                if (out_final_frame != nullptr) {
                    *out_final_frame = std::move(debounced_img);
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
    const int verify_polls = std::clamp(spec.post_click_verify_polls, 1, 5);
    const double verify_interval_s =
        (std::isfinite(spec.post_click_verify_interval_s) && spec.post_click_verify_interval_s >= 0.0)
            ? spec.post_click_verify_interval_s : 0.40;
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
                    if (out_final_frame != nullptr) *out_final_frame = std::move(bc.value);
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
            if (out_final_frame != nullptr) *out_final_frame = std::move(wc.value);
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
        for (int check = 0; check < verify_polls && !ctx.should_stop(); ++check) {
            if (check > 0 && verify_interval_s > 0.0) {
                if (!common::sleep_interruptible(&ctx.clock, verify_interval_s,
                                                 [&ctx]() { return ctx.should_stop(); })) {
                    return finish(ToolSwitchStatus::Stopped, ErrorCode::TaskCancelled, "工具复核等待中断", true);
                }
            }
            perception::FramePerception post_fp;
            if (auto after_cap = ctx.capture_into_perception(post_fp); after_cap.ok()) {
                bool post_has_probe = false;
                const bool post_eq = evaluate_spec_equipped(ctx, post_fp, spec, post_has_probe);
                if (post_eq == want_equipped) {
                    if (out_final_frame != nullptr) *out_final_frame = std::move(after_cap.value);
                    res.equipped_after = want_equipped;
                    return finish(ToolSwitchStatus::Switched, ErrorCode::None,
                                  (want_equipped ? "已复核装备「" : "已复核收起「") + spec.display_name + "」", true);
                }
                res.equipped_after = post_eq;
            }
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
