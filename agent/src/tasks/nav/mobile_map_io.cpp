#include "petit/nav/nav_session.hpp"

#include <algorithm>
#include <array>
#include <chrono>
#include <cmath>
#include <cstddef>
#include <cstdlib>
#include <map>
#include <mutex>
#include <utility>

#include "petit/common/input/input_guards.hpp"
#include "petit/common/input/touch_actions.hpp"
#include "petit/common/runtime/runtime_env.hpp"
#include "petit/common/runtime/telemetry.hpp"
#include "petit/common/runtime/timing.hpp"
#include "petit/common/text/ascii_str.hpp"
#include "petit/dialogue_detector.hpp"
#include "petit/json_lite.hpp"
#include "petit/nav/flat_grid_stitch.hpp"
#include "petit/nav/homography_stitch.hpp"
#include "petit/nav/map_player_locator.hpp"
#include "petit/nav/spherical_stitch.hpp"
#include "petit/nav/task_nav_actions.hpp"
#include "petit/png_loader.hpp"
#include "petit/task_recovery.hpp"
#include "petit/virtual_joystick.hpp"
#include "petit/water_vision.hpp"
#include "player_locator_detail.hpp"
#include "../task_internal.hpp"

namespace petit::nav {

namespace {

namespace fs = std::filesystem;

constexpr std::size_t kMaxSessionAnchors = 512;
constexpr double kMobilePhoneCloseX = 83.0;
constexpr double kMobilePhoneCloseY = 71.0;

struct AnchorKey {
    std::uint64_t island_hash = 0;
    std::uint64_t target_hash = 0;
    bool operator<(const AnchorKey& o) const noexcept {
        return (island_hash != o.island_hash) ? (island_hash < o.island_hash) : (target_hash < o.target_hash);
    }
};

struct SessionAnchorStore {
    std::mutex mu;
    std::map<AnchorKey, TileCoord> entries;
};

SessionAnchorStore& anchor_store() {
    static SessionAnchorStore store;
    return store;
}

} // namespace

std::int64_t current_epoch_sec() {
    return std::chrono::duration_cast<std::chrono::seconds>(
               std::chrono::system_clock::now().time_since_epoch())
        .count();
}

std::int64_t current_epoch_ms() {
    return std::chrono::duration_cast<std::chrono::milliseconds>(
               std::chrono::system_clock::now().time_since_epoch())
        .count();
}

fs::path resolve_pi_root(const TaskContext& ctx, const fs::path& explicit_root) {
    if (!explicit_root.empty()) return explicit_root;
    if (const auto env_p = common::get_runtime_env("PETIT_PI_ROOT");
        env_p.has_value() && !env_p->empty()) {
        return fs::path(*env_p);
    }
    if (ctx.resolver != nullptr && !ctx.resolver->resource_root().empty()) {
        const fs::path rr = ctx.resolver->resource_root();
        return rr.has_parent_path() ? rr.parent_path() : rr;
    }
    return !ctx.debug_root.empty() ? ctx.debug_root : fs::current_path();
}

void emit_nav_metric(TaskContext& ctx,
                     std::string_view island_id,
                     std::int64_t revision,
                     int targets_total,
                     int targets_done,
                     int active_zone_count,
                     double sigma_xy,
                     int reprobes,
                     double fps) {
    JsonValue o = JsonValue::object();
    o.set("island_id", std::string(island_id));
    o.set("revision", revision);
    o.set("targets_total", targets_total);
    o.set("targets_done", targets_done);
    o.set("active_zone_count", active_zone_count);
    o.set("sigma_xy", sigma_xy);
    o.set("reprobes", reprobes);
    o.set("fps", fps);
    ::petit::common::ProtocolEmitter([&ctx](std::string_view line) { ctx.emit_log(line); }).emit_metric_json(o);
}

void sleep_interruptible(TaskContext& ctx, double seconds) {
    (void)::petit::common::sleep_interruptible(
        ctx.clock,
        seconds,
        [&ctx]() { return ctx.should_stop(); },
        0.10);
}

void swipe_controlled_no_inertia(TaskContext& ctx,
                                 int x0,
                                 int y0,
                                 int x1,
                                 int y1,
                                 int dur_ms,
                                 int steps,
                                 double end_hold_s,
                                 int accessibility_min_dur_ms,
                                 const std::function<bool()>& extra_stop) {
    auto aborted = [&]() -> bool {
        return ctx.should_stop() || (extra_stop && extra_stop());
    };
    if (!ctx.touch || !ctx.clock || aborted()) return;
    const int acc_dur = std::max(dur_ms, accessibility_min_dur_ms);
    if (ctx.touch->capability().mode == BackendMode::Accessibility) {
        (void)ctx.touch->swipe(x0, y0, x1, y1, acc_dur, 0);
        return;
    }
    const auto pts = ::petit::common::interpolate_swipe_points(x0, y0, x1, y1, steps);
    const double step_s = std::max(
        0.010,
        (static_cast<double>(std::max(dur_ms, 120)) * 0.001) / static_cast<double>(pts.size()));
    if (!ctx.touch->down(0, x0, y0)) {
        (void)ctx.touch->swipe(x0, y0, x1, y1, acc_dur, 0);
        return;
    }
    ::petit::common::TouchReleaseGuard<TouchGuard> release_guard(ctx.touch);
    for (const auto& pt : pts) {
        if (aborted()) break;
        if (!ctx.touch->move(0, pt.x, pt.y)) break;
        ctx.clock->sleep_s(step_s);
    }
    if (!aborted() && end_hold_s > 0.0) {
        ctx.clock->sleep_s(end_hold_s);
    }
    (void)ctx.touch->up(0);
    release_guard.dismiss();
}

// 若当前停留在手机应用菜单页面，在保留细粒度可中断等待语义前提下复用 L2 PhoneMenuService 关闭手机菜单。
void dismiss_phone_menu_if_open(TaskContext& ctx, const ImageView* initial_fv = nullptr) {
    if (!ctx.touch || !ctx.mapper || !ctx.clock || ctx.should_stop()) return;
    services::ServiceContext sctx = petit::detail::make_service_context(ctx);
    sctx.clock.sleep_fn = [&ctx](double s) { sleep_interruptible(ctx, s); };
    perception::FramePerception fp;
    if (initial_fv != nullptr && !initial_fv->empty()) {
        fp.reset_for_frame(*initial_fv, 1);
        if (!services::PhoneMenuService::is_phone_menu_open(sctx, fp)) {
            return;
        }
    }
    if (ctx.frames != nullptr) {
        services::GuardPolicy policy = services::GuardPolicy::standard();
        policy.release_joystick_before_act = false;
        (void)services::PhoneMenuService::close_phone_menu(sctx, fp, policy);
        return;
    }
    if (initial_fv != nullptr && !initial_fv->empty()) {
        const Point close_phone = petit::detail::map_pt_720(*ctx.mapper, kMobilePhoneCloseX, kMobilePhoneCloseY);
        (void)ctx.touch->click(close_phone.x, close_phone.y);
        sleep_interruptible(ctx, 0.60);
    }
}

// 手机网格中轴匀速下滑一轮并末端停顿 60ms 消惯性；Accessibility 单指模式退回慢速 swipe。
void scroll_phone_grid_down(TaskContext& ctx) {
    if (!ctx.mapper) return;
    const Point s_from = petit::detail::map_pt_720(*ctx.mapper, 350.0, 520.0);
    const Point s_to = petit::detail::map_pt_720(*ctx.mapper, 350.0, 220.0);
    swipe_controlled_no_inertia(ctx, s_from.x, s_from.y, s_to.x, s_to.y, 260, 10, 0.06, 300);
}

// 手机网格中轴匀速上滑一轮（用于向下翻过头或顶部行漏扫时回到顶部复查）。
void scroll_phone_grid_up(TaskContext& ctx) {
    if (!ctx.mapper) return;
    const Point s_from = petit::detail::map_pt_720(*ctx.mapper, 350.0, 220.0);
    const Point s_to = petit::detail::map_pt_720(*ctx.mapper, 350.0, 520.0);
    swipe_controlled_no_inertia(ctx, s_from.x, s_from.y, s_to.x, s_to.y, 260, 10, 0.06, 300);
}

std::string normalize_phone_app_label(std::string_view raw) {
    std::string out;
    out.reserve(raw.size());
    for (std::size_t i = 0; i < raw.size();) {
        const unsigned char ch = static_cast<unsigned char>(raw[i]);
        if (ch < 0x80u) {
            if (ch != ' ' && ch != '\t' && ch != '\r' && ch != '\n' && ch != '.' && ch != '-' && ch != '_' &&
                ch != '|' && ch != '[' && ch != ']' && ch != '(' && ch != ')' && ch != ':' && ch != '/' &&
                ch != ',') {
                out.push_back(static_cast<char>(ch));
            }
            ++i;
            continue;
        }
        std::size_t step = 1;
        if ((ch & 0xE0u) == 0xC0u) step = 2;
        else if ((ch & 0xF0u) == 0xE0u) step = 3;
        else if ((ch & 0xF8u) == 0xF0u) step = 4;
        step = std::min(step, raw.size() - i);
        const std::string_view glyph = raw.substr(i, step);
        if (glyph != "·" && glyph != "•" && glyph != "「" && glyph != "」" && glyph != "【" && glyph != "】" &&
            glyph != "（" && glyph != "）" && glyph != "：" && glyph != "、" && glyph != "，" && glyph != "。") {
            out.append(glyph);
        }
        i += step;
    }
    return out;
}

bool is_map_app_distractor_text(std::string_view text) {
    return ::petit::common::contains_any(
        text, {"指引", "导览", "备忘录", "图鉴", "星图", "教程", "攻略", "任务",
               "活动", "商城", "设置", "救援", "帮助", "追踪", "暂无", "查看"});
}

// 仅接受独立的「地图 / 星球地图 / 岛屿地图」应用标签：严禁宽松子串匹配，排除「指引/导览/备忘录/图鉴/星图」及跨列合并框。
std::optional<OcrHit> find_exact_map_app_hit(TaskContext& ctx, const ImageView& frame) {
    if (!ctx.ocr || !ctx.mapper || frame.empty() || ctx.should_stop()) return std::nullopt;
    const Rect apps_roi = ctx.mapper->roi("phone_apps");
    const auto hits = petit::detail::ocr_roi(ctx, frame, apps_roi);
    if (hits.empty() || ctx.should_stop()) return std::nullopt;

    const double s = std::max(0.25, ctx.mapper->scale());
    const int min_x = apps_roi.x + std::max(10, static_cast<int>(std::lround(16.0 * s)));
    const int max_w = std::max(60, static_cast<int>(std::lround(160.0 * s)));

    std::optional<OcrHit> best;
    int best_rank = 99;
    for (const auto& h : hits) {
        if (h.box.empty() || h.text.empty()) continue;
        if (h.box.x < min_x || h.box.w > max_w) continue;
        const std::string norm = normalize_phone_app_label(h.text);
        if (norm.empty() || is_map_app_distractor_text(h.text) || is_map_app_distractor_text(norm)) {
            continue;
        }
        int rank = 99;
        if (norm == "地图") rank = 0;
        else if (norm == "星球地图" || norm == "岛屿地图") rank = 1;
        else continue;
        if (!best.has_value() || rank < best_rank || (rank == best_rank && h.score > best->score)) {
            best = h;
            best_rank = rank;
        }
    }
    return best;
}

// 手机网格 App 图标位于文字标签正上方：优先点击标签上方对应的图标中心，避免点在文字边缘串行误触相邻「指引」。
Point compute_map_app_icon_click_point(const Rect& label_box, const CoordMapper& mapper) {
    const double s = std::max(0.25, mapper.scale());
    const Rect apps_roi = mapper.roi("phone_apps");
    const int icon_offset_y = std::max(12, static_cast<int>(std::lround(34.0 * s)));
    const int min_y = apps_roi.y + std::max(8, static_cast<int>(std::lround(12.0 * s)));
    const int hi_y = std::max(min_y, label_box.center().y);
    return {
        label_box.center().x,
        std::clamp(label_box.y - icon_offset_y, min_y, hi_y),
    };
}

// 正向大地图特征确认：底部地图暗条 / 区域负荷开关 / 大地图专属顶底栏 OCR / 高置信玩家橙箭头至少命中其一。
bool has_positive_map_signal(TaskContext& ctx, const ImageView& fv) {
    if (!ctx.mapper || fv.empty()) return false;
    if (::petit::is_map_overlay_frame(fv)) return true;
    if (detect_region_load_switch(fv, nullptr) != RegionLoadSwitchState::NotFound) return true;
    if (ctx.ocr != nullptr && !ctx.should_stop()) {
        const Rect map_top_roi = petit::detail::map_720(*ctx.mapper, 880.0, 12.0, 320.0, 80.0);
        if (petit::detail::find_ocr_roi(
                ctx, fv, map_top_roi,
                {"区域负荷显示", "区域负荷", "区域负载显示", "区域负载", "图例"})
                .has_value()) {
            return true;
        }
        const Rect map_hint_roi = petit::detail::map_720(*ctx.mapper, 20.0, 580.0, 420.0, 130.0);
        if (petit::detail::find_ocr_roi(
                ctx, fv, map_hint_roi,
                {"点击地图", "星海坐标", "星球地图", "岛屿地图"})
                .has_value()) {
            return true;
        }
    }
    const auto arrows = detect_all_map_player_arrows(fv);
    return std::any_of(
        arrows.begin(), arrows.end(), [](const PlayerArrowHit& h) { return h.confidence >= 0.70; });
}

// 识别误入的「指引」/「备忘录」/「图鉴」等非地图全屏功能页，防止仅因 is_idle_hud==false 就假报开图成功。
bool is_wrong_fullscreen_page(TaskContext& ctx, const ImageView& fv) {
    if (!ctx.ocr || !ctx.mapper || fv.empty() || ctx.should_stop()) return false;
    if (::petit::is_map_overlay_frame(fv)) return false;
    const Rect header_roi = petit::detail::map_720(*ctx.mapper, 20.0, 10.0, 760.0, 105.0);
    const auto hits = petit::detail::ocr_roi(ctx, fv, header_roi);
    if (hits.empty()) return false;
    if (petit::detail::find_ocr_any(hits, {"区域负荷", "星球地图", "岛屿地图"}).has_value()) {
        return false;
    }
    return petit::detail::find_ocr_any(
               hits,
               {"指引", "新手指引", "游戏指引", "星海指引", "旅途指引", "备忘录", "图鉴", "万象收藏",
                "街市导览", "导览", "活动中心", "奇物商城", "背包", "仓库", "穿搭", "友呼", "星订单",
                "飞件箱", "设置"})
        .has_value();
}

void close_wrong_fullscreen_page(TaskContext& ctx) {
    if (!ctx.touch || !ctx.mapper || !ctx.clock || ctx.should_stop()) return;
    const Point close_pt = petit::detail::map_pt_720(*ctx.mapper, kMobileMapCloseX, kMobileMapCloseY);
    (void)ctx.touch->click(close_pt.x, close_pt.y);
    sleep_interruptible(ctx, 0.45);
    dismiss_phone_menu_if_open(ctx);
}

// 移动端大地图入口：
// 1) 点击 phone_button (62,34) 后必须校验手机菜单真正展开（复用 wait_phone_render / is_phone_menu_open）；
// 2) 仅精确匹配独立「地图」应用标签并点击文字上方图标中心，严禁盲点旧兜底坐标 (410,405)；
// 3) 点击后强制正向校验大地图已打开；若误入「指引」或其他非地图全屏页主动点右上 × 关闭并返回 false。严禁 keyevent 4！
// 从清晰的手机菜单顶栏（实测 720p box=[152,88,85,24]，置信度 ~0.999）读取本机昵称；
// 严格避开上方时间与下方 UID，严禁将昵称写入日志。
std::string try_extract_phone_profile_name(TaskContext& ctx, const ImageView& phone_frame) {
    if (!ctx.ocr || !ctx.mapper || phone_frame.empty()) return {};
    const Rect roi = petit::detail::map_720(*ctx.mapper, 130.0, 76.0, 260.0, 38.0)
                         .clamped(phone_frame.width(), phone_frame.height());
    if (roi.w < 12 || roi.h < 12) return {};
    const auto hits = ctx.ocr->recognize(phone_frame, roi);
    double best_score = -1.0;
    std::string best_name;
    for (const auto& h : hits) {
        if (h.score < 0.90) continue;
        if (h.text.find(':') != std::string::npos || h.text.find("UID") != std::string::npos ||
            h.text.find("uid") != std::string::npos) {
            continue;
        }
        const std::string cleaned = pl_detail::clean_name_token(h.text, {}, /*allow_single_char=*/true);
        if (cleaned.empty() || cleaned.size() > 48u) continue;
        if (h.score > best_score) {
            best_score = h.score;
            best_name = cleaned;
        }
    }
    return best_name;
}

bool open_mobile_map(TaskContext& ctx,
                     double settle_s,
                     std::string* out_profile_name,
                     MapOpenFailure* out_failure) {
    if (out_profile_name != nullptr) out_profile_name->clear();
    auto fail_with = [&](MapOpenFailure reason) noexcept -> bool {
        if (out_failure != nullptr) {
            *out_failure = reason;
        }
        return false;
    };
    if (out_failure != nullptr) {
        *out_failure = MapOpenFailure::None;
    }
    if (ctx.recheck_stopped()) return fail_with(MapOpenFailure::Stopped);
    if (!ctx.frames || !ctx.touch || !ctx.clock || !ctx.mapper) return fail_with(MapOpenFailure::MapOpenFailed);

    auto dismiss_phone_on_stop = [&]() {
        const Point close_phone = petit::detail::map_pt_720(*ctx.mapper, kMobilePhoneCloseX, kMobilePhoneCloseY);
        (void)ctx.touch->click(close_phone.x, close_phone.y);
    };

    // 若当前已在大地图界面（像素预门控 + 顶栏 OCR 双重确认，绝不误把 3D 噪点/雪地当成大地图），直接复用零点击；
    // 若已在手机菜单内勿重复点击手机钮，防止将其意外关掉。
    bool phone_already_open = false;
    Image pre_frame;
    if (auto pre_cap = ctx.frames->capture(); pre_cap.ok() && !pre_cap.value.empty()) {
        if (::petit::is_map_overlay_frame(pre_cap.value.view())) {
            return true;
        }
        if (ctx.ocr != nullptr &&
            detect_region_load_switch(pre_cap.value.view(), nullptr) != RegionLoadSwitchState::NotFound) {
            const Rect top_r = petit::detail::map_720(*ctx.mapper, 880.0, 12.0, 310.0, 76.0);
            if (petit::detail::find_ocr_roi(
                    ctx, pre_cap.value.view(), top_r,
                    {"区域负荷显示", "区域负荷", "区域负载显示", "区域负载"})
                    .has_value()) {
                return true;
            }
        }
        if (ctx.recheck_stopped()) return fail_with(MapOpenFailure::Stopped);
        if (petit::detail::is_phone_menu_open(ctx, pre_cap.value.view())) {
            phone_already_open = true;
            pre_frame = std::move(pre_cap.value);
        }
    }

    // 预检 OCR 耗时期间若收到外部停机/硬拒绝熔断，直接退出，严禁继续点击手机钮。
    if (ctx.recheck_stopped()) return fail_with(MapOpenFailure::Stopped);

    if (!phone_already_open) {
        const Point phone_pt = ctx.mapper->has_point("phone_button")
                                   ? ctx.mapper->point("phone_button")
                                   : petit::detail::map_pt_720(*ctx.mapper, kMobilePhoneBtnX, kMobilePhoneBtnY);
        bool phone_opened = false;
        for (int attempt = 0; attempt < 2 && !ctx.should_stop(); ++attempt) {
            if (!ctx.touch->click(phone_pt.x, phone_pt.y)) {
                return fail_with(ctx.recheck_stopped() ? MapOpenFailure::Stopped : MapOpenFailure::MapOpenFailed);
            }
            if (petit::detail::wait_phone_render(ctx, 3.0)) {
                phone_opened = true;
                break;
            }
            if (ctx.recheck_stopped()) {
                dismiss_phone_on_stop();
                return fail_with(MapOpenFailure::Stopped);
            }
            if (auto c = ctx.frames->capture();
                c.ok() && !c.value.empty() && petit::detail::is_phone_menu_open(ctx, c.value.view())) {
                phone_opened = true;
                pre_frame = std::move(c.value);
                break;
            }
        }
        if (ctx.recheck_stopped()) {
            dismiss_phone_on_stop();
            return fail_with(MapOpenFailure::Stopped);
        }
        if (!phone_opened) {
            petit::detail::emit_warn(ctx, "点击手机按钮后未确认手机菜单展开，中止开图");
            return fail_with(MapOpenFailure::MapOpenFailed);
        }
        // 真实等待模式下给手机滑入动画留出 0.35s 稳定时间，防止图标仍在滑动时误点到相邻「指引」。
        if (settle_s >= 1.0) {
            sleep_interruptible(ctx, 0.35);
            if (ctx.recheck_stopped()) {
                dismiss_phone_on_stop();
                return fail_with(MapOpenFailure::Stopped);
            }
            pre_frame = {};
        }
    }

    Image phone_name_frame;
    auto capture_and_find_map_app = [&]() -> std::optional<OcrHit> {
        auto cap = ctx.frames->capture();
        if (!cap.ok() || cap.value.empty()) return std::nullopt;
        phone_name_frame = cap.value;
        return find_exact_map_app_hit(ctx, cap.value.view());
    };

    std::optional<OcrHit> map_hit =
        !pre_frame.empty()
            ? (phone_name_frame = pre_frame, find_exact_map_app_hit(ctx, pre_frame.view()))
            : capture_and_find_map_app();
    if (ctx.recheck_stopped()) {
        dismiss_phone_on_stop();
        return fail_with(MapOpenFailure::Stopped);
    }

    for (int round = 0; round < 2 && !map_hit.has_value(); ++round) {
        scroll_phone_grid_down(ctx);
        sleep_interruptible(ctx, 0.45);
        if (ctx.recheck_stopped()) {
            dismiss_phone_on_stop();
            return fail_with(MapOpenFailure::Stopped);
        }
        map_hit = capture_and_find_map_app();
        if (ctx.recheck_stopped()) {
            dismiss_phone_on_stop();
            return fail_with(MapOpenFailure::Stopped);
        }
    }

    // 若向下两轮未见独立「地图」，上滑一轮回顶部复查一次，仍未命中则安全关手机返回 false（严禁盲点旧坐标）。
    if (!map_hit.has_value() && !ctx.should_stop()) {
        scroll_phone_grid_up(ctx);
        sleep_interruptible(ctx, 0.45);
        if (ctx.recheck_stopped()) {
            dismiss_phone_on_stop();
            return fail_with(MapOpenFailure::Stopped);
        }
        map_hit = capture_and_find_map_app();
        if (ctx.recheck_stopped()) {
            dismiss_phone_on_stop();
            return fail_with(MapOpenFailure::Stopped);
        }
    }

    if (!map_hit.has_value()) {
        dismiss_phone_menu_if_open(ctx);
        petit::detail::emit_warn(ctx, "手机菜单未识别到独立「地图」应用图标，严禁盲点兜底坐标，已安全关闭手机并中止开图");
        return fail_with(MapOpenFailure::MapOpenFailed);
    }

    if (out_profile_name != nullptr && !phone_name_frame.empty()) {
        *out_profile_name = try_extract_phone_profile_name(ctx, phone_name_frame.view());
    }
    const Point map_icon_pt = compute_map_app_icon_click_point(map_hit->box, *ctx.mapper);
    if (!ctx.touch->click(map_icon_pt.x, map_icon_pt.y)) {
        dismiss_phone_menu_if_open(ctx);
        return fail_with(ctx.recheck_stopped() ? MapOpenFailure::Stopped : MapOpenFailure::MapOpenFailed);
    }
    // 真机实测点击「地图」1.5s 时橙箭头仍半透明淡入（V_med≈164），需等满 ~1.8s 才稳定亮出（V_med≈207..236）；
    // 默认/常规调用（settle_s >= 1.0s）自动保证 >= 1.80s 等待，单测显式传短 settle_s（如 0.05s/0.2s）原样保留。
    const double eff_settle_s = (settle_s >= 1.0) ? std::clamp(std::max(settle_s, 1.80), 0.05, 8.0)
                                                  : std::clamp(settle_s, 0.05, 8.0);
    sleep_interruptible(ctx, eff_settle_s);
    if (ctx.recheck_stopped()) {
        (void)close_mobile_map(ctx);
        return fail_with(MapOpenFailure::Stopped);
    }

    // 打开后正向验证（最多复核 3 帧以吸收大地图加载过渡）：
    // 1) 室内暂不可用 / 呼叫救援弹窗 / 仍停留在手机菜单 / 误入「指引」等非地图全屏页 -> 主动安全退出并返回 false；
    // 2) 必须命中至少一项正向大地图特征才返回 true，绝不因 !is_idle_hud 假报成功。
    Image last_frame;
    for (int poll = 0; poll < 5 && !ctx.should_stop(); ++poll) {
        if (poll > 0) {
            sleep_interruptible(ctx, 0.45);
            if (ctx.recheck_stopped()) {
                (void)close_mobile_map(ctx);
                return fail_with(MapOpenFailure::Stopped);
            }
        }
        auto post_cap = ctx.frames->capture();
        if (!post_cap.ok() || post_cap.value.empty()) {
            continue;
        }
        last_frame = std::move(post_cap.value);
        const ImageView fv = last_frame.view();

        if (ctx.ocr != nullptr) {
            const Rect modal_roi = petit::detail::map_720(*ctx.mapper, 180.0, 120.0, 920.0, 500.0);
            const auto modal_hits = petit::detail::ocr_roi(ctx, fv, modal_roi);
            const bool is_service_unavailable =
                petit::detail::find_ocr_any(modal_hits, {"暂不可用", "当前区域", "无法使用"}).has_value();
            if (is_service_unavailable) {
                petit::detail::emit_warn(ctx, "检测到「该服务在当前区域暂不可用」（疑似位于海洋馆/房屋等室内），先关手机并向门口方向寻路走出室内……");
                dismiss_phone_menu_if_open(ctx, &fv);
                if (!ctx.should_stop() && ctx.touch && ctx.mapper && ctx.clock) {
                    petit::VirtualJoystick exit_joy(*ctx.touch, *ctx.mapper, *ctx.clock);
                    // 室内（海洋馆/小屋）出口通常位于正南侧（摇杆下推 +pi/2），先向正南直走 3.5s，再左右微摆扫过门口触发传送。
                    (void)exit_joy.step_move(petit::VirtualJoystick::kPi * 0.5, 1.0, 3.2, true);
                    if (!ctx.should_stop()) {
                        (void)exit_joy.step_move(petit::VirtualJoystick::kPi * 0.68, 0.9, 1.2, true);
                    }
                    if (!ctx.should_stop()) {
                        (void)exit_joy.step_move(petit::VirtualJoystick::kPi * 0.32, 0.9, 1.2, true);
                    }
                    if (!ctx.should_stop()) {
                        (void)exit_joy.step_move(petit::VirtualJoystick::kPi * 0.5, 1.0, 2.0, true);
                    }
                    sleep_interruptible(ctx, 2.0);
                }
                return fail_with(ctx.recheck_stopped() ? MapOpenFailure::Stopped
                                                       : MapOpenFailure::ServiceUnavailableIndoor);
            }
            const bool is_rescue_modal =
                petit::detail::find_ocr_any(modal_hits, {"呼叫救援", "被困住了", "呼叫络米星联"}).has_value();
            if (is_rescue_modal) {
                const auto cancel_hit = petit::detail::find_ocr_any(modal_hits, {"取消"});
                if (cancel_hit.has_value() && !cancel_hit->box.empty()) {
                    const Point pt = cancel_hit->box.center();
                    (void)ctx.touch->click(pt.x, pt.y);
                } else {
                    const auto pills = DialogueDetector::find_choice_pills(fv, *ctx.mapper);
                    if (!pills.empty()) {
                        const auto bottom_it = std::max_element(
                            pills.begin(), pills.end(),
                            [](const Rect& a, const Rect& b) { return a.center().y < b.center().y; });
                        const Point pt = bottom_it->center();
                        (void)ctx.touch->click(pt.x, pt.y);
                    } else {
                        const Point fb = petit::detail::map_pt_720(*ctx.mapper, 945.0, 397.0);
                        (void)ctx.touch->click(fb.x, fb.y);
                    }
                }
                sleep_interruptible(ctx, 0.45);
                dismiss_phone_menu_if_open(ctx);
                petit::detail::emit_warn(ctx, "打开大地图时误弹「呼叫救援」确认框，已自动取消并中止开图");
                return fail_with(MapOpenFailure::MapOpenFailed);
            }
        }
        if (petit::detail::is_phone_menu_open(ctx, fv)) {
            dismiss_phone_menu_if_open(ctx, &fv);
            petit::detail::emit_warn(ctx, "点击地图图标后仍停留在手机菜单，已关闭手机并中止开图");
            return fail_with(MapOpenFailure::MapRejectedIndoor);
        }
        if (is_wrong_fullscreen_page(ctx, fv)) {
            petit::detail::emit_warn(ctx, "点击地图后误入非地图全屏页（如指引/功能页），主动关闭 × 并中止开图");
            close_wrong_fullscreen_page(ctx);
            return fail_with(MapOpenFailure::MapOpenFailed);
        }
        const bool confirmed_map = has_positive_map_signal(ctx, fv);
        if (petit::is_text_input_modal_open(fv, *ctx.mapper) && !confirmed_map) {
            petit::detail::emit_warn(ctx, "打开大地图后检测到文本输入弹窗遮挡，中止开图");
            return fail_with(MapOpenFailure::MapOpenFailed);
        }
        if (confirmed_map) {
            return true;
        }
    }

    if (ctx.recheck_stopped()) {
        (void)close_mobile_map(ctx);
        return fail_with(MapOpenFailure::Stopped);
    }
    if (last_frame.empty()) {
        petit::detail::emit_warn(ctx, "点击地图图标后抓帧失败，无法确认大地图打开，中止开图");
        return fail_with(MapOpenFailure::MapOpenFailed);
    }
    const ImageView last_fv = last_frame.view();
    const bool back_in_world =
        (ctx.hud_probe != nullptr && ctx.hud_probe->is_idle_hud(last_fv, *ctx.mapper)) ||
        petit::detail::is_main_world_hud(ctx, last_fv);
    if (back_in_world) {
        petit::detail::emit_warn(ctx, "点击地图图标后仍处于主世界 3D 画面（未进入大地图），中止开图");
        return fail_with(MapOpenFailure::MapRejectedIndoor);
    }
    if (petit::detail::is_phone_menu_open(ctx, last_fv)) {
        dismiss_phone_menu_if_open(ctx, &last_fv);
        return fail_with(MapOpenFailure::MapRejectedIndoor);
    }
    petit::detail::emit_warn(ctx, "点击地图图标后未检测到正向大地图特征（疑似误入指引/其他非地图全屏页），主动关闭 × 并中止开图");
    close_wrong_fullscreen_page(ctx);
    return fail_with(MapOpenFailure::MapOpenFailed);
}

// 关闭大地图：
// 1) 调用前先抓帧：若已在主世界闲置 HUD 直接返回 true 绝不误点 (1212,54) 打开背包；若已在手机菜单则直接点 (83,71) 退出；
// 2) 点完大地图右上角 X (1212,54) 后每 0.25s 轮询最多 1.3s：一见手机应用菜单立刻点 (83,71) 并等 0.55s 确认退回主世界；
//    仅当轮询 >=0.75s 仍检出高置信 M 图橙箭头且非手机/非主世界 HUD 时补点 1 次 (1212,54) 再轮询关手机。严禁 keyevent 4！
bool close_mobile_map(TaskContext& ctx, double settle_s) {
    if (!ctx.touch || !ctx.mapper || !ctx.clock) return false;

    if (ctx.frames != nullptr && !ctx.should_stop()) {
        if (auto pre_cap = ctx.frames->capture(); pre_cap.ok() && !pre_cap.value.empty()) {
            const ImageView pre_fv = pre_cap.value.view();
            if (petit::detail::is_phone_menu_open(ctx, pre_fv)) {
                dismiss_phone_menu_if_open(ctx, &pre_fv);
                return true;
            }
            if (ctx.hud_probe != nullptr && ctx.hud_probe->is_idle_hud(pre_fv, *ctx.mapper)) {
                return true;
            }
        }
    }

    const Point close_pt = petit::detail::map_pt_720(*ctx.mapper, kMobileMapCloseX, kMobileMapCloseY);
    const bool clicked = ctx.touch->click(close_pt.x, close_pt.y);
    const double base_wait_s = std::clamp(settle_s, 0.05, 4.0);
    if (!clicked || ctx.frames == nullptr || ctx.should_stop()) {
        sleep_interruptible(ctx, base_wait_s);
        return clicked;
    }

    auto poll_after_close = [&](bool allow_retry, bool& out_still_on_map) {
        out_still_on_map = false;
        const bool real_settle = (base_wait_s >= 0.40);
        const double max_poll_s = real_settle ? std::max(1.80, base_wait_s) : std::max(1.30, base_wait_s);
        const double t_start = ctx.clock->now_s();
        while (!ctx.should_stop()) {
            const double elapsed_before = ctx.clock->now_s() - t_start;
            const double rem = max_poll_s - elapsed_before;
            if (rem <= 1e-4) break;
            sleep_interruptible(ctx, std::min(0.25, rem));
            if (ctx.should_stop()) break;

            auto cap = ctx.frames->capture();
            if (!cap.ok() || cap.value.empty()) continue;
            const ImageView fv = cap.value.view();
            if (petit::detail::is_phone_menu_open(ctx, fv)) {
                dismiss_phone_menu_if_open(ctx, &fv);
                if (real_settle && !ctx.should_stop()) {
                    sleep_interruptible(ctx, 0.25);
                    dismiss_phone_menu_if_open(ctx);
                }
                return;
            }
            if (ctx.hud_probe != nullptr && ctx.hud_probe->is_idle_hud(fv, *ctx.mapper)) {
                // 关大地图回退到手机菜单滑入动画期间，右侧主世界 HUD 可能先短暂露出一帧；
                // 真实等待模式下额外隔 0.25s 复检手机菜单，防滑入漏关。
                if (real_settle && !ctx.should_stop()) {
                    sleep_interruptible(ctx, 0.25);
                    dismiss_phone_menu_if_open(ctx);
                }
                return;
            }
            const double elapsed_now = ctx.clock->now_s() - t_start;
            if (allow_retry && elapsed_now >= 0.75 - 1e-6 && !petit::detail::is_main_world_hud(ctx, fv)) {
                bool still_on_map = ::petit::is_map_overlay_frame(fv) ||
                                    detect_region_load_switch(fv, nullptr) != RegionLoadSwitchState::NotFound;
                if (!still_on_map) {
                    const auto arrows = detect_all_map_player_arrows(fv);
                    still_on_map = std::any_of(
                        arrows.begin(), arrows.end(), [](const PlayerArrowHit& h) { return h.confidence >= 0.70; });
                }
                if (still_on_map) {
                    out_still_on_map = true;
                    return;
                }
            }
        }
    };

    bool still_on_map = false;
    poll_after_close(/*allow_retry=*/true, still_on_map);
    if (still_on_map && !ctx.should_stop()) {
        (void)ctx.touch->click(close_pt.x, close_pt.y);
        bool unused = false;
        poll_after_close(/*allow_retry=*/false, unused);
    }
    // 实机抓包证实：关图/退手机菜单后的 3D 视口渐隐阶段约 0.50s 会静默吞掉第一段转镜拖拽，
    // 真实等待模式下额外等待 0.55s 确保主世界 3D 相机触控层完全接管后再返回。
    if (base_wait_s >= 0.40 && !ctx.should_stop()) {
        sleep_interruptible(ctx, 0.55);
    }
    return clicked;
}

// 真机虚拟屏多指捏合经常不生效且 2 轮要花 1-2s，统一改为点左侧 '-' 钮；
// 4 次在最大档起步时没有余量，取 6 次覆盖 5 档缩放并吸收动画期间的漏点，
// 已到最小档后继续点会被游戏钳制，多出的耗时仅约 0.36s。
bool ensure_min_map_zoom(TaskContext& ctx,
                         bool assume_min_zoom,
                         double manual_zoom_grace_s) {
    (void)assume_min_zoom;
    (void)manual_zoom_grace_s;
    if (!ctx.touch || !ctx.clock || !ctx.mapper) return false;
    const Point zoom_out_pt = petit::detail::map_pt_720(*ctx.mapper, kMobileMapZoomOutX, kMobileMapZoomOutY);
    constexpr int kZoomOutClicks = 6;
    constexpr double kZoomOutGapS = 0.18;
    for (int i = 0; i < kZoomOutClicks && !ctx.should_stop(); ++i) {
        (void)ctx.touch->click(zoom_out_pt.x, zoom_out_pt.y);
        sleep_interruptible(ctx, kZoomOutGapS);
    }
    return !ctx.should_stop();
}

bool ensure_max_map_zoom(TaskContext& ctx, double deadline_s) {
    if (!ctx.touch || !ctx.clock || !ctx.mapper || ctx.should_stop()) return false;
    auto expired = [&]() -> bool {
        return ctx.should_stop() || (deadline_s > 0.0 && ctx.clock->now_s() >= deadline_s);
    };
    auto sleep_bounded = [&](double sec) -> bool {
        if (sec <= 0.0) return !expired();
        const double target = ctx.clock->now_s() + sec;
        const double dl = (deadline_s > 0.0) ? std::min(target, deadline_s) : target;
        while (!expired()) {
            const double rem = dl - ctx.clock->now_s();
            if (rem <= 1e-4) break;
            ctx.clock->sleep_s(std::min(0.10, rem));
        }
        return !expired();
    };
    if (expired()) return false;

    const Point zoom_in_pt = petit::detail::map_pt_720(*ctx.mapper, kMobileMapZoomInX, kMobileMapZoomInY);
    // 对齐 BPP EnsureMapAndGridOpenAsync：连点 8 次 '+' (间隔 180ms + 末尾 250ms 稳定)，确保从最低缩放档也能 100% 推满最大倍率。
    constexpr int kZoomInClicks = 8;
    constexpr double kZoomInGapS = 0.18;
    for (int i = 0; i < kZoomInClicks; ++i) {
        if (expired()) return false;
        if (!ctx.touch->click(zoom_in_pt.x, zoom_in_pt.y)) {
            return false;
        }
        if (!sleep_bounded(kZoomInGapS)) {
            return false;
        }
    }
    if (!sleep_bounded(0.25)) {
        return false;
    }
    return !expired();
}

bool set_mobile_region_load_grid(TaskContext& ctx, bool enable) {
    if (!ctx.frames || !ctx.touch || !ctx.clock || !ctx.mapper || ctx.should_stop()) return false;
    auto cap = ctx.frames->capture();
    if (!cap.ok() || cap.value.empty()) return false;

    Point sw_pt = petit::detail::map_pt_720(*ctx.mapper, kMobileMapRegionLoadX, kMobileMapRegionLoadY);
    auto probe_pill_green_at = [&](const ImageView& fv, Point center) -> RegionLoadSwitchState {
        const double sc = std::max(0.25, ctx.mapper->scale());
        const int hw = std::max(10, static_cast<int>(std::lround(34.0 * sc)));
        const int hh = std::max(6, static_cast<int>(std::lround(14.0 * sc)));
        const Rect pr = Rect{center.x - hw, center.y - hh, hw * 2, hh * 2}.clamped(fv.width(), fv.height());
        if (pr.empty() || fv.channels() < 3) return RegionLoadSwitchState::Off;
        int warm_g = 0, tot = 0;
        const int ch = fv.channels();
        for (int y = pr.y; y < pr.bottom(); ++y) {
            const std::uint8_t* row = fv.row(y);
            for (int x = pr.x; x < pr.right(); ++x) {
                const std::uint8_t* p = row + static_cast<std::size_t>(x) * static_cast<std::size_t>(ch);
                const int b = p[0], g = p[1], r = p[2];
                ++tot;
                if (g >= 132 && g >= b + 35 && r >= b + 15) ++warm_g;
            }
        }
        return (tot > 0 && static_cast<double>(warm_g) / static_cast<double>(tot) >= 0.14)
                   ? RegionLoadSwitchState::On
                   : RegionLoadSwitchState::Off;
    };

    RegionLoadSwitchState st = detect_region_load_switch(cap.value.view(), &sw_pt);
    if (st == RegionLoadSwitchState::NotFound && ctx.ocr != nullptr) {
        const Rect top_r = petit::detail::map_720(*ctx.mapper, 880.0, 12.0, 310.0, 76.0);
        if (const auto hit = petit::detail::find_ocr_roi(
                ctx, cap.value.view(), top_r,
                {"区域负荷显示", "区域负荷", "区域负载显示", "区域负载"});
            hit.has_value()) {
            const double s = std::max(0.25, ctx.mapper->scale());
            sw_pt = Point{std::min(cap.value.width() - 8,
                                   hit->box.right() + static_cast<int>(std::lround(42.0 * s))),
                          static_cast<int>(std::lround(hit->box.center().y))};
            st = probe_pill_green_at(cap.value.view(), sw_pt);
        }
    }
    if (st == RegionLoadSwitchState::NotFound) {
        return false;
    }
    const RegionLoadSwitchState target_st = enable ? RegionLoadSwitchState::On : RegionLoadSwitchState::Off;
    if (st == target_st) {
        return true;
    }
    for (int attempt = 0; attempt < 3 && !ctx.should_stop(); ++attempt) {
        (void)ctx.touch->click(sw_pt.x, sw_pt.y);
        sleep_interruptible(ctx, 0.38);
        if (ctx.should_stop()) return false;
        auto cap2 = ctx.frames->capture();
        if (!cap2.ok() || cap2.value.empty()) continue;
        RegionLoadSwitchState st2 = detect_region_load_switch(cap2.value.view(), nullptr);
        if (st2 == RegionLoadSwitchState::NotFound) {
            st2 = probe_pill_green_at(cap2.value.view(), sw_pt);
        }
        if (st2 == target_st) {
            return true;
        }
        if (enable && has_green_chunk_grid_lines(cap2.value.view())) {
            return true;
        }
    }
    return false;
}

std::string ocr_planet_name(TaskContext& ctx, const ImageView& map_frame, std::string_view fallback) {
    if (!ctx.ocr || !ctx.mapper || map_frame.empty()) return std::string(fallback);
    const Rect title_roi = petit::detail::map_720(*ctx.mapper, 28.0, 16.0, 360.0, 72.0);
    for (const auto& h : petit::detail::ocr_roi(ctx, map_frame, title_roi)) {
        if (h.text.size() >= 2u) return h.text;
    }
    return std::string(fallback);
}

NameOcrCallback make_name_ocr_cb(TaskContext& ctx) {
    if (!ctx.ocr) return {};
    return [&ctx](const ImageView& frame, const Rect& roi) -> std::string {
        const auto hits = ctx.ocr->recognize(frame, roi.clamped(frame.width(), frame.height()));
        return hits.empty() ? std::string{} : hits.front().text;
    };
}

FullOcrCallback make_full_ocr_cb(TaskContext& ctx) {
    if (!ctx.ocr) return {};
    return [&ctx](const ImageView& frame, const Rect& roi) -> std::vector<OcrHit> {
        return ctx.ocr->recognize(frame, roi.clamped(frame.width(), frame.height()));
    };
}

std::optional<std::pair<std::string, double>> locate_cached_island(
    const fs::path& pi_root,
    std::string_view preferred_id,
    std::string_view fingerprint_id,
    const ImageView& center_frame,
    double match_ncc_thresh,
    std::string_view planet_name) {
    auto try_direct = [&](std::string_view id) -> std::optional<std::pair<std::string, double>> {
        if (id.empty() || !is_safe_island_id(id)) return std::nullopt;
        const auto dir = island_dir_path(pi_root, id);
        std::error_code ec;
        if (!dir.ok() || !fs::exists(dir.value / "pano_meta.json", ec)) return std::nullopt;
        double ncc = 1.0;
        if (!center_frame.empty()) {
            const fs::path thumb_p = dir.value / "center_thumb.png";
            const fs::path pano_p = dir.value / "pano_rect.png";
            if (fs::exists(thumb_p, ec)) {
                if (auto p = load_png_file(thumb_p); p.ok()) {
                    ncc = std::max(compute_center_frame_ncc(center_frame, p.value.view()),
                                   compute_highpass_center_ncc(center_frame, p.value.view()));
                }
            } else if (fs::exists(pano_p, ec)) {
                if (auto p = load_png_file(pano_p); p.ok()) {
                    ncc = std::max(compute_center_frame_ncc(center_frame, p.value.view()),
                                   compute_highpass_center_ncc(center_frame, p.value.view()));
                }
            }
        }
        return std::make_pair(std::string(id), ncc);
    };

    if (auto direct = try_direct(preferred_id); direct.has_value()) return direct;
    if (auto fp = try_direct(fingerprint_id); fp.has_value()) return fp;
    if (center_frame.empty()) return std::nullopt;

    // 优先使用去暗角对数同态高通 + dHash + 唯一同名降阈联合岛屿匹配（抗季节/光照/径向暗角）。
    std::vector<IslandMatchCandidate> hp_cands;
    std::vector<std::pair<std::string, Image>> ncc_cands;
    for (const auto& id : list_cached_island_ids(pi_root)) {
        const auto dir = island_dir_path(pi_root, id);
        if (!dir.ok()) continue;
        IslandMatchCandidate cand{};
        cand.island_id = id;
        if (auto mr = load_island_meta(dir.value / "pano_meta.json"); mr.ok()) {
            cand.display_name = mr.value.display_name;
            cand.center_dhash = mr.value.center_dhash;
        }
        std::error_code ec;
        if (fs::exists(dir.value / "center_thumb.png", ec)) {
            if (auto t = load_png_file(dir.value / "center_thumb.png"); t.ok()) {
                cand.center_thumb = std::move(t.value);
            }
        }
        if (fs::exists(dir.value / "pano_rect.png", ec)) {
            if (auto p = load_png_file(dir.value / "pano_rect.png"); p.ok()) {
                ncc_cands.emplace_back(id, p.value);
                cand.pano_image = std::move(p.value);
            }
        }
        hp_cands.push_back(std::move(cand));
    }

    HighpassIslandMatchOptions hp_opt{};
    hp_opt.ncc_thresh = std::min(0.58, match_ncc_thresh);
    if (auto hp = match_existing_island_id_highpass(center_frame, planet_name, hp_cands, hp_opt); hp.has_value()) {
        return hp;
    }
    if (auto ncc_hit = match_cached_island_by_ncc(center_frame, ncc_cands, match_ncc_thresh); ncc_hit.has_value()) {
        return ncc_hit;
    }

    auto has_grid = [&](const std::string& id) {
        const auto d = island_dir_path(pi_root, id);
        std::error_code ec;
        return d.ok() && fs::exists(d.value / "grid.bin", ec);
    };
    if (!planet_name.empty() && planet_name != "island") {
        std::string unique_name_id;
        int name_matches = 0;
        for (const auto& c : hp_cands) {
            if (!c.display_name.empty() && c.display_name == planet_name && has_grid(c.island_id)) {
                unique_name_id = c.island_id;
                ++name_matches;
            }
        }
        if (name_matches == 1) {
            return std::make_pair(unique_name_id, 0.50);
        }
    }
    if (hp_cands.size() == 1u && has_grid(hp_cands[0].island_id)) {
        const auto& c = hp_cands[0];
        if (planet_name.empty() || planet_name == "island" || c.display_name.empty() ||
            c.display_name == planet_name) {
            return std::make_pair(c.island_id, 0.45);
        }
    }
    return std::nullopt;
}

namespace {

struct HighpassMatchHit {
    bool ok = false;
    double ox = 0.0;
    double oy = 0.0;
    double ncc = -1.0;
};

// 在浮点同态高通图 src(sw x sh) 的子窗 [rx0, rx0+rw) x [ry0, ry0+rh) 内匹配模板 tpl(tw x th)。
HighpassMatchHit match_highpass_subwindow(const std::vector<float>& src_hp,
                                          const std::vector<float>& src_vf,
                                          int sw,
                                          int sh,
                                          const std::vector<float>& tpl_hp,
                                          int tw,
                                          int th,
                                          int rx0,
                                          int ry0,
                                          int rw,
                                          int rh,
                                          double min_cov = 0.25) {
    HighpassMatchHit out{};
    if (tw <= 0 || th <= 0 || sw < tw || sh < th) return out;
    rx0 = std::clamp(rx0, 0, sw - tw);
    ry0 = std::clamp(ry0, 0, sh - th);
    rw = std::clamp(rw, tw, sw - rx0);
    rh = std::clamp(rh, th, sh - ry0);

    std::vector<float> sub_hp(static_cast<std::size_t>(rw) * static_cast<std::size_t>(rh));
    std::vector<float> sub_vf(static_cast<std::size_t>(rw) * static_cast<std::size_t>(rh));
    for (int y = 0; y < rh; ++y) {
        const auto s_off = static_cast<std::size_t>(ry0 + y) * static_cast<std::size_t>(sw) +
                           static_cast<std::size_t>(rx0);
        const auto d_off = static_cast<std::size_t>(y) * static_cast<std::size_t>(rw);
        std::copy_n(src_hp.data() + s_off, static_cast<std::size_t>(rw), sub_hp.data() + d_off);
        std::copy_n(src_vf.data() + s_off, static_cast<std::size_t>(rw), sub_vf.data() + d_off);
    }

    int mw = 0, mh = 0;
    const auto resp = detail::match_template_ccoeff_normed_f32(
        sub_hp.data(), rw, rh, tpl_hp.data(), tw, th, &mw, &mh);
    if (resp.empty() || mw <= 0 || mh <= 0) return out;

    const auto win_ok = detail::valid_template_window_mask(
        sub_hp.data(), sub_vf.data(), rw, rh, tw, th, min_cov, 2e-4);
    const bool use_mask = (win_ok.size() == resp.size());

    int bx = -1, by = -1;
    double best = -2.0;
    for (int y = 0; y < mh; ++y) {
        const auto roff = static_cast<std::size_t>(y) * static_cast<std::size_t>(mw);
        for (int x = 0; x < mw; ++x) {
            const std::size_t idx = roff + static_cast<std::size_t>(x);
            if (use_mask && win_ok[idx] == 0) continue;
            const double v = static_cast<double>(resp[idx]);
            if (std::isfinite(v) && v > best) {
                best = v;
                bx = x;
                by = y;
            }
        }
    }
    if (bx < 0 && mw == 1 && mh == 1 && std::isfinite(resp[0])) {
        bx = 0;
        by = 0;
        best = static_cast<double>(resp[0]);
    }
    if (bx < 0) return out;

    double sub_x = 0.0, sub_y = 0.0;
    if (bx > 0 && bx + 1 < mw) {
        const double l = resp[static_cast<std::size_t>(by * mw + bx - 1)];
        const double c = resp[static_cast<std::size_t>(by * mw + bx)];
        const double r = resp[static_cast<std::size_t>(by * mw + bx + 1)];
        const double denom = l - 2.0 * c + r;
        if (std::abs(denom) > 1e-6) sub_x = std::clamp(0.5 * (l - r) / denom, -0.5, 0.5);
    }
    if (by > 0 && by + 1 < mh) {
        const double u = resp[static_cast<std::size_t>((by - 1) * mw + bx)];
        const double c = resp[static_cast<std::size_t>(by * mw + bx)];
        const double d = resp[static_cast<std::size_t>((by + 1) * mw + bx)];
        const double denom = u - 2.0 * c + d;
        if (std::abs(denom) > 1e-6) sub_y = std::clamp(0.5 * (u - d) / denom, -0.5, 0.5);
    }

    out.ok = true;
    out.ox = static_cast<double>(rx0 + bx) + sub_x;
    out.oy = static_cast<double>(ry0 + by) + sub_y;
    out.ncc = best;
    return out;
}

std::vector<float> build_nonblack_valid_f32(const ImageView& bgr) {
    const int w = bgr.width(), h = bgr.height(), ch = bgr.channels();
    std::vector<float> vf(static_cast<std::size_t>(w) * static_cast<std::size_t>(h), 0.0f);
    for (int y = 0; y < h; ++y) {
        const std::uint8_t* row = bgr.row(y);
        const auto roff = static_cast<std::size_t>(y) * static_cast<std::size_t>(w);
        for (int x = 0; x < w; ++x) {
            const std::uint8_t* p = row + static_cast<std::size_t>(x) * static_cast<std::size_t>(ch);
            std::uint8_t mx = 0;
            for (int k = 0; k < ch; ++k) mx = std::max(mx, p[k]);
            vf[roff + static_cast<std::size_t>(x)] = (mx > 4u) ? 1.0f : 0.0f;
        }
    }
    return vf;
}

// Match a max-zoom view in the rectified grid's coordinate system. Cache
// geometry is measured when stitching, so the green overlay can be off now.
struct GridCamera {
    const MapGridProjection& fit;
    Rect crop;
    double scale;
    double cy;

    Vec2d from_screen(Vec2d p) const {
        const double dy = (p.y - crop.y) / scale - cy;
        const double s = 16.0 / (1.0 + fit.k * dy);
        return {((p.x - crop.x) / scale - fit.cx) * s / fit.pitch_x, dy * s / fit.pitch_y};
    }

    Vec2d to_screen(double x, double y) const {
        const double dy = y * fit.pitch_y / 16.0;
        const double s = scale / (1.0 - fit.k * dy);
        return {crop.x + scale * fit.cx + s * x * fit.pitch_x / 16.0, crop.y + scale * cy + s * dy};
    }
};

// Chroma + luminance + spatial gradient magnitude features.
// Every channel is matched strictly with zero-mean, unit-variance Pearson NCC so
// day/night/sunset/overcast/snow shifts in brightness or color tint remain invariant.
struct MapColor {
    float u, v, l, g;
};

MapColor map_color(const ImageView& view, int x, int y, int r) {
    int b = 0, g = 0, red = 0;
    for (int dy : {-r, 0, r}) {
        const auto* row = view.row(y + dy);
        for (int dx : {-r, 0, r}) {
            const auto* p = row + (x + dx) * view.channels();
            b += p[0];
            g += p[1];
            red += p[2];
        }
    }
    const float sum = static_cast<float>(std::max(1, b + g + red));
    const float norm = 1.f / sum;
    const float lum =
        (0.114f * static_cast<float>(b) + 0.587f * static_cast<float>(g) + 0.299f * static_cast<float>(red)) /
        (9.0f * 255.0f);
    return {static_cast<float>(b - g) * norm, static_cast<float>(red - g) * norm, lum, 0.0f};
}

// 连续双线性色彩采样：消除精搜阶段整像素截断导致的 ±0.5px 系统偏置，支撑 <0.03 格亚像素定位。
MapColor map_color_bilinear(const ImageView& view, double fx, double fy, int r) {
    const int x0_base = static_cast<int>(std::floor(fx));
    const int y0_base = static_cast<int>(std::floor(fy));
    const double wx = fx - static_cast<double>(x0_base);
    const double wy = fy - static_cast<double>(y0_base);
    const double w00 = (1.0 - wx) * (1.0 - wy);
    const double w10 = wx * (1.0 - wy);
    const double w01 = (1.0 - wx) * wy;
    const double w11 = wx * wy;
    const int ch = view.channels();
    double b = 0.0, g = 0.0, red = 0.0;
    for (int dy : {-r, 0, r}) {
        const auto* row0 = view.row(y0_base + dy);
        const auto* row1 = view.row(y0_base + dy + 1);
        for (int dx : {-r, 0, r}) {
            const int sx0 = (x0_base + dx) * ch;
            const int sx1 = sx0 + ch;
            const auto* p00 = row0 + sx0;
            const auto* p10 = row0 + sx1;
            const auto* p01 = row1 + sx0;
            const auto* p11 = row1 + sx1;
            b += w00 * p00[0] + w10 * p10[0] + w01 * p01[0] + w11 * p11[0];
            g += w00 * p00[1] + w10 * p10[1] + w01 * p01[1] + w11 * p11[1];
            red += w00 * p00[2] + w10 * p10[2] + w01 * p01[2] + w11 * p11[2];
        }
    }
    const double sum = std::max(1.0, b + g + red);
    const float norm = static_cast<float>(1.0 / sum);
    const float lum =
        static_cast<float>((0.114 * b + 0.587 * g + 0.299 * red) / (9.0 * 255.0));
    return {static_cast<float>(b - g) * norm, static_cast<float>(red - g) * norm, lum, 0.0f};
}

// A 16-cell lattice identifies only a phase. Fold ridges into one
// period, and require multiple distinct lines before trusting a phase.
struct GridVotes {
    static constexpr int bins = 256;
    std::array<double, bins> count{};
    std::array<double, bins> lo{}, hi{};

    void vote(double tile, double strength) {
        if (strength < 10.0)
            return;
        const int i = static_cast<int>(std::lround(tile * bins / 16.0)) & (bins - 1);
        if (count[i] == 0)
            lo[i] = hi[i] = tile;
        lo[i] = std::min(lo[i], tile);
        hi[i] = std::max(hi[i], tile);
        count[i] += std::min(strength, 45.0);
    }

    std::optional<double> phase() const {
        double total = 0, peak = 0;
        int idx = 0;
        for (int i = 0; i < bins; ++i) {
            total += count[i];
            const double v = count[(i + bins - 1) % bins] + count[i] + count[(i + 1) % bins];
            if (v > peak) {
                peak = v;
                idx = i;
            }
        }
        if (peak < 800 || peak < 6.0 * total * 3 / bins)
            return std::nullopt;
        double first = kInfCost, last = -kInfCost;
        for (int j = -1; j <= 1; ++j) {
            const int i = (idx + bins + j) % bins;
            if (count[i] < 100)
                continue;
            first = std::min(first, lo[i]);
            last = std::max(last, hi[i]);
        }
        if (last - first < 15.5)
            return std::nullopt;
        return idx * (16.0 / bins);
    }
};

std::pair<std::optional<double>, std::optional<double>> grid_phases(const ImageView& frame,
                                                                    const GridCamera& camera) {
    // The region overlay is normally turned off after stitching. Repeated
    // buildings can otherwise cast a stronger phase vote than the true grid.
    if (detect_region_load_switch(frame, nullptr) != RegionLoadSwitchState::On)
        return {};
    GridVotes vx, vy;
    const Rect rc = camera.crop;
    const int r = std::max(2, static_cast<int>(std::lround(8 * camera.scale)));
    const int step = std::max(1, r / 4);
    for (int y = rc.y + r; y < rc.bottom() - r; y += step) {
        for (int x = rc.x + r; x < rc.right() - r; x += step) {
            const auto green = [&](int dx, int dy) {
                const auto* p = frame.row(y + dy) + (x + dx) * frame.channels();
                return 0.7 * p[1] + 0.4 * p[2] - p[0];
            };
            const double v = green(0, 0);
            const double ax = v - std::max(green(-r, 0), green(r, 0));
            const double ay = v - std::max(green(0, -r), green(0, r));
            if (ax < 10 && ay < 10)
                continue;
            const auto loc = camera.from_screen({double(x), double(y)});
            vx.vote(loc.x, ax);
            vy.vote(loc.y, ay);
        }
    }
    return {vx.phase(), vy.phase()};
}

struct MapCorrelation {
    // 严格零均值归一化（仿射光照不变）：彻底不依赖绝对亮度或绝对色度，
    // 确保白天建图后在夜晚/黄昏/阴天/雪雾下全天候保持高相关性，同时以亮度+梯度结构分离平坦海滩与建筑广场。
    double u = 0, v = 0, p = 0, q = 0, aa = 0, bb = 0, ab = 0;
    double la = 0, lb = 0, laa = 0, lbb = 0, lab = 0;
    double ga = 0, gb = 0, gaa = 0, gbb = 0, gab = 0;
    int n = 0;
    void add(MapColor a, MapColor b) {
        ++n;
        u += a.u;
        v += a.v;
        p += b.u;
        q += b.v;
        aa += a.u * a.u + a.v * a.v;
        bb += b.u * b.u + b.v * b.v;
        ab += a.u * b.u + a.v * b.v;
        la += a.l;
        lb += b.l;
        laa += a.l * a.l;
        lbb += b.l * b.l;
        lab += a.l * b.l;
        ga += a.g;
        gb += b.g;
        gaa += a.g * a.g;
        gbb += b.g * b.g;
        gab += a.g * b.g;
    }
    double score(int minimum) const {
        if (n < minimum)
            return -1;
        const double inv_n = 1.0 / static_cast<double>(n);
        const double va = aa - (u * u + v * v) * inv_n;
        const double vb = bb - (p * p + q * q) * inv_n;
        const double vla = laa - (la * la) * inv_n;
        const double vlb = lbb - (lb * lb) * inv_n;
        const double vga = gaa - (ga * ga) * inv_n;
        const double vgb = gbb - (gb * gb) * inv_n;

        const bool has_uv = (std::min(va, vb) >= 0.0006 * n);
        const bool has_l = (std::min(vla, vlb) >= 0.0005 * n);
        const bool has_g = (std::min(vga, vgb) >= 0.00005 * n);
        // 平坦无纹理海面：色度与亮度方差均极低，严格拒绝作为锚点。
        if (!has_uv && !has_l)
            return -1;

        const double ncc_uv = has_uv ? ((ab - (u * p + v * q) * inv_n) / std::sqrt(va * vb)) : 0.0;
        const double ncc_l = has_l ? ((lab - (la * lb) * inv_n) / std::sqrt(vla * vlb)) : ncc_uv;
        const double ncc_g = has_g ? ((gab - (ga * gb) * inv_n) / std::sqrt(vga * vgb)) : ncc_l;

        if (has_uv && has_l) {
            // 真机全天候实测（早->晚 5h 太阳投影大幅偏移）：严格零均值 0.78*ncc_uv + 0.22*ncc_l
            // 既对昼夜/黄昏/阴天仿射光照严格不变、保留亮度对沙滩与广场的结构分离，又不因长阴影压低相关性。
            return 0.78 * ncc_uv + 0.22 * ncc_l;
        }
        if (has_uv) {
            return ncc_uv;
        }
        // 极低饱和度雪雾/暗夜海岸：色度方差不足但海陆明暗轮廓清晰时，退由零均值亮度+梯度接管。
        if (std::min(vla, vlb) < 0.0012 * n)
            return -1;
        return has_g ? (0.85 * ncc_l + 0.15 * ncc_g) : ncc_l;
    }
};

std::optional<PlayerArrowHit> register_grid_player(const ImageView& frame,
                                                   const PlayerArrowHit& player,
                                                   const ImageView& pano,
                                                   const IslandMeta& meta,
                                                   std::optional<Vec2d> predicted_pano_px,
                                                   double* score_out) {
    const auto& fit = meta.grid_projection;
    const int w = meta.grid_w, h = meta.grid_h;
    const double cell = meta.tile_size_px;
    if (pano.empty() || pano.channels() < 3 || w <= 0 || h <= 0 || w > 512 || h > 512 ||
        !(cell >= 4 && cell <= 64) || std::abs(pano.width() - w * cell) > 0.5 ||
        std::abs(pano.height() - h * cell) > 0.5 || meta.origin_px_x != 0 || meta.origin_px_y != 0)
        return std::nullopt;
    const Rect crop = FlatGridCropSpec{}.resolve_crop(frame);
    const double scale = static_cast<double>(crop.h) / fit.crop_h;
    if (scale < 0.35 || std::abs(crop.w - fit.crop_w * scale) > 4.0)
        return std::nullopt;
    const GridCamera camera{fit, crop, scale, (fit.crop_h - 1) * 0.5};
    if (player.foot_px.x < 0 || player.foot_px.y < 0 || player.foot_px.x >= frame.width() ||
        player.foot_px.y >= frame.height())
        return std::nullopt;
    const Vec2d foot = camera.from_screen(player.foot_px);
    if (!std::isfinite(foot.x) || !std::isfinite(foot.y) || std::abs(foot.x) > w ||
        std::abs(foot.y) > h)
        return std::nullopt;
    const int radius = std::max(1, static_cast<int>(std::lround(0.22 * cell)));
    const int sr = std::max(1, static_cast<int>(std::lround(0.22 * scale * fit.pitch_y / 16.0)));
    struct Sample {
        int x, y;
        MapColor color;
    };
    std::vector<Sample> coarse, fine;
    const int nx = std::min(48, static_cast<int>(fit.crop_w * 8.0 / fit.pitch_x));
    const int ny = std::min(32, static_cast<int>(fit.crop_h * 8.0 / fit.pitch_y));
    const int gw = 2 * nx + 1;
    const int gh = 2 * ny + 1;
    std::vector<MapColor> sample_grid(static_cast<std::size_t>(gw * gh));
    std::vector<std::uint8_t> sample_valid(static_cast<std::size_t>(gw * gh), 0u);
    for (int y = -ny; y <= ny; ++y) {
        for (int x = -nx; x <= nx; ++x) {
            const auto src = camera.to_screen(x + 0.5, y + 0.5);
            const int sx = static_cast<int>(std::lround(src.x)),
                      sy = static_cast<int>(std::lround(src.y));
            if (sx < crop.x + sr || sy < crop.y + sr || sx >= crop.right() - sr ||
                sy >= crop.bottom() - sr)
                continue;
            const double u = (src.x - crop.x) / crop.w, v = (src.y - crop.y) / crop.h;
            if (u < 0.045 || u > 0.93 || v < 0.04 || v > 0.96 || (u < 0.42 && v > 0.76) ||
                (u > 0.88 && v < 0.27))
                continue;
            if (std::abs(src.x - player.foot_px.x) < 65 * scale &&
                std::abs(src.y - player.foot_px.y) < 70 * scale)
                continue;
            const std::size_t gi = static_cast<std::size_t>((y + ny) * gw + (x + nx));
            sample_grid[gi] = map_color(frame, sx, sy, sr);
            sample_valid[gi] = 1u;
        }
    }
    for (int y = -ny; y <= ny; ++y) {
        for (int x = -nx; x <= nx; ++x) {
            const std::size_t gi = static_cast<std::size_t>((y + ny) * gw + (x + nx));
            if (!sample_valid[gi]) continue;
            MapColor mc = sample_grid[gi];
            const auto lum_at = [&](int qx, int qy) -> float {
                if (qx < -nx || qx > nx || qy < -ny || qy > ny) return mc.l;
                const std::size_t qi = static_cast<std::size_t>((qy + ny) * gw + (qx + nx));
                return sample_valid[qi] ? sample_grid[qi].l : mc.l;
            };
            const float gx = lum_at(x + 1, y) - lum_at(x - 1, y);
            const float gy = lum_at(x, y + 1) - lum_at(x, y - 1);
            mc.g = std::hypot(gx, gy);
            const Sample s{x, y, mc};
            fine.push_back(s);
            if (x % 2 == 0 && y % 2 == 0)
                coarse.push_back(s);
        }
    }
    if (coarse.size() < 36)
        return std::nullopt;

    // Search all possible chunk identities, not just the nearest repeat of a
    // green grid line. A flat sea or two equally good coasts cannot be an anchor.
    std::vector<MapColor> atlas(static_cast<std::size_t>(w) * h);
    for (int y = 0; y < h; ++y)
        for (int x = 0; x < w; ++x)
            atlas[static_cast<std::size_t>(y) * w + x] = map_color(pano,
                                                                   static_cast<int>((x + 0.5) * cell),
                                                                   static_cast<int>((y + 0.5) * cell),
                                                                   radius);
    for (int y = 0; y < h; ++y) {
        for (int x = 0; x < w; ++x) {
            const float lx0 = (x > 0) ? atlas[static_cast<std::size_t>(y) * w + (x - 1)].l
                                      : atlas[static_cast<std::size_t>(y) * w + x].l;
            const float lx1 = (x + 1 < w) ? atlas[static_cast<std::size_t>(y) * w + (x + 1)].l
                                          : atlas[static_cast<std::size_t>(y) * w + x].l;
            const float ly0 = (y > 0) ? atlas[static_cast<std::size_t>(y - 1) * w + x].l
                                      : atlas[static_cast<std::size_t>(y) * w + x].l;
            const float ly1 = (y + 1 < h) ? atlas[static_cast<std::size_t>(y + 1) * w + x].l
                                          : atlas[static_cast<std::size_t>(y) * w + x].l;
            atlas[static_cast<std::size_t>(y) * w + x].g = std::hypot(lx1 - lx0, ly1 - ly0);
        }
    }
    struct Peak {
        int x, y;
        double score;
    };
    std::vector<Peak> peaks;
    const auto [phase_x, phase_y] = grid_phases(frame, camera);
    const int min_coarse = static_cast<int>(coarse.size() * 0.60);
    auto search = [&](bool constrain_grid) {
        peaks.clear();
        for (int y = 0; y < h; ++y) {
            if (constrain_grid && phase_y && std::abs(std::remainder(y + *phase_y, 16.0)) > 1.5)
                continue;
            for (int x = 0; x < w; ++x) {
                if (constrain_grid && phase_x && std::abs(std::remainder(x + *phase_x, 16.0)) > 1.5)
                    continue;
                MapCorrelation c;
                for (const auto& s : coarse) {
                    const int xx = x + s.x, yy = y + s.y;
                    if (xx >= 0 && xx < w && yy >= 0 && yy < h)
                        c.add(s.color, atlas[static_cast<std::size_t>(yy) * w + xx]);
                }
                const double score = c.score(min_coarse);
                if (score >= 0.55)
                    peaks.push_back({x, y, score});
            }
        }
    };
    search(true);
    // If the overlay is weak or partially covered, let the map texture
    // recover the match. Do not relax the usual ambiguity or quality gates.
    if ((phase_x || phase_y) &&
        std::none_of(peaks.begin(), peaks.end(), [](const Peak& p) { return p.score >= 0.80; }))
        search(false);
    if (peaks.empty())
        return std::nullopt;
    Peak best = *std::max_element(
        peaks.begin(), peaks.end(), [](const Peak& a, const Peak& b) { return a.score < b.score; });
    std::vector<Peak> rivals;
    for (const auto& p : peaks) {
        if (std::hypot(p.x - best.x, p.y - best.y) > 3.0 && p.score > best.score - 0.045) {
            rivals.push_back(p);
        }
    }
    if (!rivals.empty()) {
        // 多峰竞争（典型如对称海岸段）：仅当提供有效航位先验 predicted_pano_px 且唯一候选落入物理连续半径（<=20 格）、
        // 其余竞争峰均远离（>=32 格）时才用连续性消歧；否则严格拒绝防误锚定。
        bool disambiguated = false;
        if (predicted_pano_px.has_value() &&
            std::isfinite(predicted_pano_px->x) && std::isfinite(predicted_pano_px->y)) {
            const Vec2d pred_t = meta.px_to_tile(predicted_pano_px->x, predicted_pano_px->y);
            std::vector<Peak> cands = rivals;
            cands.push_back(best);
            std::optional<Peak> near_peak;
            int near_cnt = 0;
            bool other_too_close = false;
            for (const auto& c : cands) {
                const double d = std::hypot((c.x + foot.x) - pred_t.x, (c.y + foot.y) - pred_t.y);
                if (d <= 20.0) {
                    if (!near_peak.has_value() || std::hypot(c.x - near_peak->x, c.y - near_peak->y) > 3.0) {
                        ++near_cnt;
                    }
                    if (!near_peak.has_value() || c.score > near_peak->score) {
                        near_peak = c;
                    }
                } else if (d < 32.0) {
                    other_too_close = true;
                }
            }
            if (near_cnt == 1 && !other_too_close && near_peak.has_value()) {
                best = *near_peak;
                disambiguated = true;
            }
        }
        if (!disambiguated) {
            if (score_out) *score_out = -best.score; // 负值显式标记多峰竞争拒识，便于闭环日志区分低分与双峰冲突
            return std::nullopt;
        }
    }

    auto sample_pano_feat = [&](double tx, double ty) -> std::optional<MapColor> {
        const double fx = (tx + 0.5) * cell;
        const double fy = (ty + 0.5) * cell;
        if (fx < static_cast<double>(radius) ||
            fx >= static_cast<double>(pano.width() - radius - 1) ||
            fy < static_cast<double>(radius) ||
            fy >= static_cast<double>(pano.height() - radius - 1)) {
            return std::nullopt;
        }
        MapColor mc = map_color_bilinear(pano, fx, fy, radius);
        // 梯度通道同样按连续双线性插值采样，避免细搜步长 <1 格时阶梯跳变。
        const double gx_c = std::clamp(tx, 0.0, static_cast<double>(w - 1));
        const double gy_c = std::clamp(ty, 0.0, static_cast<double>(h - 1));
        const int ix0 = std::clamp(static_cast<int>(std::floor(gx_c)), 0, w - 1);
        const int iy0 = std::clamp(static_cast<int>(std::floor(gy_c)), 0, h - 1);
        const int ix1 = std::min(ix0 + 1, w - 1);
        const int iy1 = std::min(iy0 + 1, h - 1);
        const double wx = gx_c - static_cast<double>(ix0);
        const double wy = gy_c - static_cast<double>(iy0);
        const double g00 = atlas[static_cast<std::size_t>(iy0) * w + ix0].g;
        const double g10 = atlas[static_cast<std::size_t>(iy0) * w + ix1].g;
        const double g01 = atlas[static_cast<std::size_t>(iy1) * w + ix0].g;
        const double g11 = atlas[static_cast<std::size_t>(iy1) * w + ix1].g;
        mc.g = static_cast<float>((1.0 - wx) * (1.0 - wy) * g00 + wx * (1.0 - wy) * g10 +
                                  (1.0 - wx) * wy * g01 + wx * wy * g11);
        return mc;
    };

    auto eval_fine_score = [&](double ox, double oy) -> double {
        MapCorrelation c;
        for (const auto& s : fine) {
            if (const auto pf = sample_pano_feat(ox + s.x, oy + s.y); pf.has_value()) {
                c.add(s.color, *pf);
            }
        }
        return c.score(static_cast<int>(fine.size() * 0.60));
    };

    Vec2d origin{static_cast<double>(best.x), static_cast<double>(best.y)};
    double best_score = -1.0;
    for (double step : {0.5, 0.125, 0.03125}) {
        const auto base = origin;
        for (int j = -2; j <= 2; ++j) {
            for (int i = -2; i <= 2; ++i) {
                const Vec2d pos{base.x + i * step, base.y + j * step};
                const double score = eval_fine_score(pos.x, pos.y);
                if (score > best_score) {
                    best_score = score;
                    origin = pos;
                }
            }
        }
    }
    // 亚格 1D 分离抛物线拟合，在 0.03125 步长基础上进一步压低量化噪声。
    if (best_score >= 0.65) {
        constexpr double kSubStep = 0.03125;
        const double sx_l = eval_fine_score(origin.x - kSubStep, origin.y);
        const double sx_r = eval_fine_score(origin.x + kSubStep, origin.y);
        const double sy_u = eval_fine_score(origin.x, origin.y - kSubStep);
        const double sy_d = eval_fine_score(origin.x, origin.y + kSubStep);
        const double den_x = sx_l - 2.0 * best_score + sx_r;
        const double den_y = sy_u - 2.0 * best_score + sy_d;
        double dx_sub = 0.0;
        double dy_sub = 0.0;
        if (sx_l > 0.0 && sx_r > 0.0 && den_x < -1e-6) {
            dx_sub = std::clamp(0.5 * (sx_l - sx_r) / den_x, -0.5, 0.5) * kSubStep;
        }
        if (sy_u > 0.0 && sy_d > 0.0 && den_y < -1e-6) {
            dy_sub = std::clamp(0.5 * (sy_u - sy_d) / den_y, -0.5, 0.5) * kSubStep;
        }
        if (std::abs(dx_sub) > 1e-6 || std::abs(dy_sub) > 1e-6) {
            const double refined = eval_fine_score(origin.x + dx_sub, origin.y + dy_sub);
            if (refined >= best_score - 1e-4) {
                origin.x += dx_sub;
                origin.y += dy_sub;
                best_score = std::max(best_score, refined);
            }
        }
    }
    if (score_out)
        *score_out = best_score;
    // 已通过前方严格唯一峰竞争门控（rivals 间距 >3 格且差值 <=0.045 必拒/消歧），
    // 0.65 门槛足以拦掉所有平坦海面与误配准，同时兼容跨 5h 黄昏/暗夜长阴影下的真实配准（实测 0.67..0.93）。
    if (best_score < 0.65)
        return std::nullopt;
    auto project = [&](Vec2d src) {
        const auto q = camera.from_screen(src);
        return meta.tile_to_px(origin.x + q.x, origin.y + q.y);
    };
    PlayerArrowHit out = player;
    out.foot_px = project(player.foot_px);
    if (!is_projected_pt_in_valid_pano(pano, out.foot_px))
        return std::nullopt;
    out.centroid_px = project(player.centroid_px);
    out.apex_px = project(player.apex_px);
    if (!player.bbox_px.empty()) {
        const auto& b = player.bbox_px;
        // Perspective varies with y. Either top or bottom may be wider.
        const auto tl = project({double(b.x), double(b.y)});
        const auto tr = project({double(b.right()), double(b.y)});
        const auto bl = project({double(b.x), double(b.bottom())});
        const auto br = project({double(b.right()), double(b.bottom())});
        const int x0 = static_cast<int>(std::floor(std::min(tl.x, bl.x)));
        const int x1 = static_cast<int>(std::ceil(std::max(tr.x, br.x)));
        const int y0 = static_cast<int>(std::floor(tl.y));
        const int y1 = static_cast<int>(std::ceil(br.y));
        out.bbox_px = Rect{x0, y0, x1 - x0, y1 - y0}.clamped(pano.width(), pano.height());
    }
    return out;
}

} // namespace

std::optional<PlayerArrowHit> project_map_hit_to_pano_px(const ImageView& frame_bgr,
                                                         const PlayerArrowHit& screen_hit,
                                                         const ImageView& pano_bgr,
                                                         const IslandMeta& meta,
                                                         std::optional<Vec2d> predicted_pano_px,
                                                         double* out_reg_ncc) {
    if (out_reg_ncc != nullptr) *out_reg_ncc = 0.0;
    if (frame_bgr.empty() || frame_bgr.width() < 16 || frame_bgr.height() < 16) {
        return std::nullopt;
    }

    Image frame_owned;
    ImageView frame_view = frame_bgr;
    if (frame_bgr.channels() != 3) {
        frame_owned = to_bgr24(frame_bgr);
        frame_view = frame_owned.view();
    }
    // 纯 B 档 terrain_only 无有效视觉全景坐标系；即使磁盘残留历史 pano_rect.png 亦必须显式拒投影。
    if (meta.terrain_only) {
        return std::nullopt;
    }
    if (meta.flat_max_zoom && meta.grid_projection.valid() && !meta.use_spherical_unwarp) {
        return register_grid_player(frame_view, screen_hit, pano_bgr, meta, predicted_pano_px, out_reg_ncc);
    }
    const int fw = frame_view.width();
    const int fh = frame_view.height();
    const bool do_unwarp = meta.use_spherical_unwarp && (std::min(fw, fh) >= 256);

    PlayerArrowHit out_hit = screen_hit;
    Image strip_owned;
    ImageView strip_view = frame_view;
    Image strip_vm;

    if (do_unwarp) {
        const SphericalUnwarpSpec spec{};
        const SphericalRemapLut lut = build_spherical_remap_lut(fw, fh, spec);
        if (lut.empty()) return std::nullopt;
        strip_owned = unwarp_spherical_bgr(frame_view, lut, &strip_vm);
        strip_view = strip_owned.view();

        const auto p_foot = project_frame_pt_to_unwarped(screen_hit.foot_px.x, screen_hit.foot_px.y, lut, spec);
        if (!p_foot.has_value()) return std::nullopt;
        const auto p_cent = project_frame_pt_to_unwarped(screen_hit.centroid_px.x, screen_hit.centroid_px.y, lut, spec);
        const auto p_apex = project_frame_pt_to_unwarped(screen_hit.apex_px.x, screen_hit.apex_px.y, lut, spec);
        out_hit.foot_px = *p_foot;
        out_hit.centroid_px = p_cent.value_or(*p_foot);
        out_hit.apex_px = p_apex.value_or(out_hit.centroid_px);
        if (!screen_hit.bbox_px.empty()) {
            const auto b0 = project_frame_pt_to_unwarped(screen_hit.bbox_px.x, screen_hit.bbox_px.y, lut, spec);
            const auto b1 = project_frame_pt_to_unwarped(screen_hit.bbox_px.right(), screen_hit.bbox_px.bottom(), lut, spec);
            if (b0.has_value() && b1.has_value()) {
                const int bx0 = static_cast<int>(std::floor(std::min(b0->x, b1->x)));
                const int by0 = static_cast<int>(std::floor(std::min(b0->y, b1->y)));
                const int bx1 = static_cast<int>(std::ceil(std::max(b0->x, b1->x)));
                const int by1 = static_cast<int>(std::ceil(std::max(b0->y, b1->y)));
                out_hit.bbox_px = {bx0, by0, std::max(1, bx1 - bx0), std::max(1, by1 - by0)};
            }
        }
    }

    const int sw = strip_view.width();
    const int sh = strip_view.height();

    // 缺视觉全景图时（无论是否纯 B）均无配准证据，严禁将屏幕像素直接当全景点并返回 NCC=1.0。
    if (pano_bgr.empty()) {
        return std::nullopt;
    }
    Image pano_owned;
    ImageView pano_view = pano_bgr;
    if (pano_bgr.channels() != 3) {
        pano_owned = to_bgr24(pano_bgr);
        pano_view = pano_owned.view();
    }
    const int pw = pano_view.width();
    const int ph = pano_view.height();

    double ox = 0.0;
    double oy = 0.0;
    double best_ncc = -1.0;

    if (pw < sw || ph < sh) {
        const auto reg = register_tile_pair(pano_view, strip_view, {0.0, 0.0}, 32);
        if (!reg.ok || reg.ncc < 0.25) return std::nullopt;
        ox = reg.dx;
        oy = reg.dy;
        best_ncc = reg.ncc;
    } else {
        auto hp_strip = compute_homomorphic_highpass(strip_view);
        const auto hp_pano = compute_homomorphic_highpass(pano_view);
        if (hp_strip.empty() || hp_pano.empty()) return std::nullopt;

        // 屏蔽动态标签、球面无效边角及当前玩家自身框，防止移动后的玩家箭头干扰模板相关。
        const Image dyn = build_dynamic_label_mask(strip_view);
        const Rect arrow_pad = Rect{
            static_cast<int>(std::floor(out_hit.centroid_px.x)) - 28,
            static_cast<int>(std::floor(out_hit.centroid_px.y)) - 42,
            56,
            68,
        }.clamped(sw, sh);
        for (int y = 0; y < sh; ++y) {
            const std::uint8_t* dr = dyn.empty() ? nullptr : dyn.row(y);
            const std::uint8_t* vr = strip_vm.empty() ? nullptr : strip_vm.row(y);
            const auto roff = static_cast<std::size_t>(y) * static_cast<std::size_t>(sw);
            for (int x = 0; x < sw; ++x) {
                const bool in_arrow = (x >= arrow_pad.x && x < arrow_pad.right() &&
                                       y >= arrow_pad.y && y < arrow_pad.bottom());
                if (in_arrow || (dr != nullptr && dr[x] != 0) || (vr != nullptr && vr[x] == 0)) {
                    hp_strip[roff + static_cast<std::size_t>(x)] = 0.0f;
                }
            }
        }
        if (detail::buf_std_f32(hp_strip.data(), hp_strip.size()) < 1e-3 ||
            detail::buf_std_f32(hp_pano.data(), hp_pano.size()) < 1e-3) {
            return std::nullopt;
        }

        const auto pano_vf = build_nonblack_valid_f32(pano_view);
        const double ds = (std::max(sw, sh) >= 240) ? 0.5 : 1.0;
        const int dw_p = std::max(16, static_cast<int>(std::lround(pw * ds)));
        const int dh_p = std::max(16, static_cast<int>(std::lround(ph * ds)));

        const auto hp_pano_s = (ds < 0.99) ? detail::resize_f32_area(hp_pano.data(), pw, ph, dw_p, dh_p) : hp_pano;
        const auto vf_pano_s = (ds < 0.99) ? detail::resize_f32_area(pano_vf.data(), pw, ph, dw_p, dh_p) : pano_vf;
        const double sx = static_cast<double>(dw_p) / static_cast<double>(pw);
        const double sy = static_cast<double>(dh_p) / static_cast<double>(ph);

        // 同尺寸（pw == sw && ph == sh）不再短路假返 NCC=1.0：取屏蔽玩家框后的中央核心子块做真实平移搜索，
        // 既可识别 0 偏移同画布，也能精确检出同尺寸平移量，并在失配/空白图时返回 nullopt。
        const bool same_dims = (pw == sw && ph == sh);
        int tpl_x0 = 0;
        int tpl_y0 = 0;
        int tpl_w = sw;
        int tpl_h = sh;
        std::vector<float> hp_tpl;
        const std::vector<float>* hp_tpl_ptr = &hp_strip;
        if (same_dims && sw >= 32 && sh >= 32) {
            tpl_w = std::max(16, static_cast<int>(std::floor(sw * 0.68)));
            tpl_h = std::max(16, static_cast<int>(std::floor(sh * 0.68)));
            tpl_x0 = (sw - tpl_w) / 2;
            tpl_y0 = (sh - tpl_h) / 2;
            hp_tpl.resize(static_cast<std::size_t>(tpl_w) * static_cast<std::size_t>(tpl_h));
            for (int y = 0; y < tpl_h; ++y) {
                const auto src_off =
                    static_cast<std::size_t>(tpl_y0 + y) * static_cast<std::size_t>(sw) +
                    static_cast<std::size_t>(tpl_x0);
                const auto dst_off = static_cast<std::size_t>(y) * static_cast<std::size_t>(tpl_w);
                std::copy_n(hp_strip.data() + src_off, tpl_w, hp_tpl.data() + dst_off);
            }
            if (detail::buf_std_f32(hp_tpl.data(), hp_tpl.size()) >= 1e-3) {
                hp_tpl_ptr = &hp_tpl;
            } else {
                tpl_x0 = 0;
                tpl_y0 = 0;
                tpl_w = sw;
                tpl_h = sh;
            }
        }

        const int dw_s = std::clamp(static_cast<int>(std::lround(tpl_w * ds)), 16, dw_p);
        const int dh_s = std::clamp(static_cast<int>(std::lround(tpl_h * ds)), 16, dh_p);
        const auto hp_strip_s =
            (ds < 0.99) ? detail::resize_f32_area(hp_tpl_ptr->data(), tpl_w, tpl_h, dw_s, dh_s)
                        : *hp_tpl_ptr;

        HighpassMatchHit hit{};
        if (predicted_pano_px.has_value()) {
            const double exp_ox_s = (predicted_pano_px->x - out_hit.foot_px.x + static_cast<double>(tpl_x0)) * sx;
            const double exp_oy_s = (predicted_pano_px->y - out_hit.foot_px.y + static_cast<double>(tpl_y0)) * sy;
            const int rad = std::max(80, std::min(dw_s, dh_s) / 2);
            const int rx0 = static_cast<int>(std::floor(exp_ox_s)) - rad;
            const int ry0 = static_cast<int>(std::floor(exp_oy_s)) - rad;
            hit = match_highpass_subwindow(hp_pano_s, vf_pano_s, dw_p, dh_p,
                                           hp_strip_s, dw_s, dh_s,
                                           rx0, ry0, dw_s + 2 * rad, dh_s + 2 * rad, 0.25);
        }
        if (!hit.ok || hit.ncc < 0.45) {
            const auto full_hit = match_highpass_subwindow(hp_pano_s, vf_pano_s, dw_p, dh_p,
                                                           hp_strip_s, dw_s, dh_s,
                                                           0, 0, dw_p, dh_p, 0.25);
            if (full_hit.ok && (!hit.ok || full_hit.ncc > hit.ncc)) {
                hit = full_hit;
            }
        }
        if (hit.ok && hit.ncc >= 0.25) {
            ox = hit.ox / sx - static_cast<double>(tpl_x0);
            oy = hit.oy / sy - static_cast<double>(tpl_y0);
            best_ncc = hit.ncc;

            // 0.5x 粗配准后在全分辨率 ±4px 局部窗做亚像素精修，消除降采样量化误差。
            if (ds < 0.99 && pw > tpl_w && ph > tpl_h) {
                constexpr int kRefRad = 4;
                const int rx0 = static_cast<int>(std::lround(ox + static_cast<double>(tpl_x0))) - kRefRad;
                const int ry0 = static_cast<int>(std::lround(oy + static_cast<double>(tpl_y0))) - kRefRad;
                const auto fine = match_highpass_subwindow(hp_pano, pano_vf, pw, ph,
                                                           *hp_tpl_ptr, tpl_w, tpl_h,
                                                           rx0, ry0, tpl_w + 2 * kRefRad, tpl_h + 2 * kRefRad, 0.20);
                if (fine.ok && fine.ncc >= 0.25) {
                    ox = fine.ox - static_cast<double>(tpl_x0);
                    oy = fine.oy - static_cast<double>(tpl_y0);
                    best_ncc = fine.ncc;
                }
            }
        } else if (same_dims) {
            // 同尺寸大偏移超出核心块搜索范围时，补用相位相关+重叠 ZNCC 兜底校验（失配仍返 nullopt）。
            const auto reg = register_tile_pair(pano_view, strip_view, {0.0, 0.0}, 32);
            if (!reg.ok || reg.ncc < 0.25) return std::nullopt;
            ox = reg.dx;
            oy = reg.dy;
            best_ncc = reg.ncc;
        } else {
            return std::nullopt;
        }
    }

    out_hit.foot_px.x += ox;
    out_hit.foot_px.y += oy;
    out_hit.centroid_px.x += ox;
    out_hit.centroid_px.y += oy;
    out_hit.apex_px.x += ox;
    out_hit.apex_px.y += oy;
    out_hit.bbox_px.x += static_cast<int>(std::lround(ox));
    out_hit.bbox_px.y += static_cast<int>(std::lround(oy));

    if (!is_projected_pt_in_valid_pano(pano_view, out_hit.foot_px)) {
        return std::nullopt;
    }
    if (out_reg_ncc != nullptr) *out_reg_ncc = best_ncc;
    return out_hit;
}

std::optional<Vec2d> estimate_coarse_highpass_shift(const ImageView& prev_pano_bgr,
                                                    const ImageView& new_pano_bgr,
                                                    double* out_ncc) {
    if (out_ncc != nullptr) *out_ncc = -1.0;
    if (prev_pano_bgr.empty() || new_pano_bgr.empty()) return std::nullopt;
    Image prev_owned, new_owned;
    ImageView prev_v = (prev_pano_bgr.channels() == 3) ? prev_pano_bgr : (prev_owned = to_bgr24(prev_pano_bgr)).view();
    ImageView new_v = (new_pano_bgr.channels() == 3) ? new_pano_bgr : (new_owned = to_bgr24(new_pano_bgr)).view();

    const int pw = prev_v.width(), ph = prev_v.height();
    const int nw = new_v.width(), nh = new_v.height();
    if (pw < 32 || ph < 32 || nw < 32 || nh < 32) return std::nullopt;

    // 从新全景中央取核心块（保证宽/高不超过旧全景 80%，留足自由平移搜索空间）。
    const int cw = std::min(nw, std::max(24, static_cast<int>(std::floor(pw * 0.78))));
    const int ch = std::min(nh, std::max(24, static_cast<int>(std::floor(ph * 0.78))));
    const int cx0 = std::max(0, (nw - cw) / 2);
    const int cy0 = std::max(0, (nh - ch) / 2);
    const ImageView tpl_v = new_v.subview({cx0, cy0, cw, ch});

    const auto hp_prev = compute_homomorphic_highpass(prev_v);
    const auto hp_tpl = compute_homomorphic_highpass(tpl_v);
    if (hp_prev.empty() || hp_tpl.empty() ||
        detail::buf_std_f32(hp_prev.data(), hp_prev.size()) < 1e-3 ||
        detail::buf_std_f32(hp_tpl.data(), hp_tpl.size()) < 1e-3) {
        return std::nullopt;
    }

    const auto prev_vf = build_nonblack_valid_f32(prev_v);
    const int max_dim = std::max(pw, ph);
    const double ds = (max_dim >= 1600) ? 0.25 : ((max_dim >= 600) ? 0.5 : 1.0);
    const int dw_p = std::max(24, static_cast<int>(std::lround(pw * ds)));
    const int dh_p = std::max(24, static_cast<int>(std::lround(ph * ds)));
    const int dw_t = std::clamp(static_cast<int>(std::lround(cw * ds)), 16, dw_p);
    const int dh_t = std::clamp(static_cast<int>(std::lround(ch * ds)), 16, dh_p);

    const auto hp_prev_s = (ds < 0.99) ? detail::resize_f32_area(hp_prev.data(), pw, ph, dw_p, dh_p) : hp_prev;
    const auto vf_prev_s = (ds < 0.99) ? detail::resize_f32_area(prev_vf.data(), pw, ph, dw_p, dh_p) : prev_vf;
    const auto hp_tpl_s = (ds < 0.99) ? detail::resize_f32_area(hp_tpl.data(), cw, ch, dw_t, dh_t) : hp_tpl;

    const auto hit = match_highpass_subwindow(hp_prev_s, vf_prev_s, dw_p, dh_p,
                                              hp_tpl_s, dw_t, dh_t, 0, 0, dw_p, dh_p, 0.25);
    if (!hit.ok || hit.ncc < 0.30) return std::nullopt;

    const double sx = static_cast<double>(dw_p) / static_cast<double>(pw);
    const double sy = static_cast<double>(dh_p) / static_cast<double>(ph);
    if (out_ncc != nullptr) *out_ncc = hit.ncc;
    return Vec2d{hit.ox / sx - static_cast<double>(cx0),
                 hit.oy / sy - static_cast<double>(cy0)};
}

std::optional<PlayerArrowHit> reprobe_player_on_map(TaskContext& ctx,
                                                    const IslandMeta& meta,
                                                    const Pose2D& predicted_pose,
                                                    const CalibrationData& calib,
                                                    bool assume_min_zoom,
                                                    double grace_s,
                                                    bool* out_map_opened,
                                                    const ImageView& pano_bgr,
                                                    std::string* out_confirmed_name) {
    if (out_map_opened != nullptr) *out_map_opened = false;
    if (out_confirmed_name != nullptr) out_confirmed_name->clear();
    std::string phone_profile_name;
    if (!open_mobile_map(ctx, 1.85, &phone_profile_name)) return std::nullopt;
    if (out_map_opened != nullptr) *out_map_opened = true;
    MapOverlayGuard close_guard(ctx);

    // 手机菜单顶栏高置信真名优先于可能被 M 图小字 OCR 污染的历史 self_player_name。
    const std::string effective_name =
        !phone_profile_name.empty() ? phone_profile_name : calib.self_player_name;
    if (out_confirmed_name != nullptr && !phone_profile_name.empty()) {
        *out_confirmed_name = phone_profile_name;
    }

    // NAV-15 统一单调硬超时护栏（14s）：包住前置宽视野闭环搜索、最大放大与兜底螺旋搜索全程，
    // 同时严守 PR #54 先宽视野定位再最大放大次序！
    const double reprobe_deadline = ctx.clock ? (ctx.clock->now_s() + 14.0) : 1e18;
    auto timed_out = [&]() -> bool {
        return ctx.should_stop() || (ctx.clock != nullptr && ctx.clock->now_s() >= reprobe_deadline);
    };

    const Vec2d pred_pano_px = meta.tile_to_px(predicted_pose.x, predicted_pose.y);
    auto project_closed_result = [&](const MapPlayerLocateSummary& closed,
                                     bool force_unverified_identity,
                                     double* out_ncc = nullptr) -> std::optional<PlayerArrowHit> {
        if (out_ncc != nullptr) *out_ncc = 0.0;
        if (!closed.succeeded || !closed.detection.has_value() || closed.frame.empty()) {
            return std::nullopt;
        }
        const auto& det = *closed.detection;
        PlayerArrowHit ph{};
        ph.foot_px = det.player_pos;
        ph.centroid_px = det.orange_arrow.has_value() ? det.orange_arrow->centroid : det.player_pos;
        ph.apex_px = det.orange_arrow.has_value() ? det.orange_arrow->tip : ph.centroid_px;
        ph.yaw_deg = det.orange_arrow.has_value()
                         ? normalize_angle_deg(det.orange_arrow->compass_heading_deg)
                         : predicted_pose.yaw_deg;
        ph.yaw_known = det.orange_arrow.has_value();
        ph.confidence = det.confidence;
        ph.area_px = det.orange_arrow.has_value() ? det.orange_arrow->area : 0;
        ph.bbox_px = det.orange_arrow.has_value() ? det.orange_arrow->bbox : det.nameplate_bbox.value_or(Rect{});
        ph.matched_name = det.name_text;
        ph.tier = PlayerLocateTier::Arrow;
        ph.identity_confirmed = force_unverified_identity ? false : det.identity_confirmed;
        return project_map_hit_to_pano_px(closed.frame.view(), ph, pano_bgr, meta, pred_pano_px, out_ncc);
    };

    if (meta.flat_max_zoom) {
        // PR #54 (commit 43f43a5)：先在默认宽视野下找到并居中角色，再连点 8 次 '+' 放大至最大平面倍率做二次微调与配准，
        // 彻底避免一开图先放大 8 档把视口缩成 1/12 全岛导致角色飞出屏幕盲搜超时！
        const double closed_dl =
            (!effective_name.empty() && ctx.clock != nullptr)
                ? std::min(reprobe_deadline, ctx.clock->now_s() + 11.5)
                : reprobe_deadline;
        auto closed = locate_player_on_map_closed_loop(
            ctx, effective_name, 14, /*ensure_map_open=*/false, /*close_on_finish=*/false,
            /*enable_ocr=*/!effective_name.empty(), 0.24, /*zoom_max_after_found=*/true,
            meta.display_name, closed_dl);
        double reg_ncc = 0.0;
        if (auto proj = project_closed_result(closed, /*force_unverified_identity=*/false, &reg_ncc); proj.has_value()) {
            const Vec2d pt = meta.px_to_tile(proj->foot_px.x, proj->foot_px.y);
            PETIT_DBG_LOG(ctx, "[REPROBE] closed_ok pans=" + std::to_string(closed.pan_steps) +
                                   " s=" + std::to_string(closed.elapsed_seconds) +
                                   " ncc=" + std::to_string(reg_ncc) +
                                   " tile=(" + std::to_string(pt.x) + "," + std::to_string(pt.y) + ")" +
                                   " yaw=" + std::to_string(proj->yaw_deg) +
                                   " msg=" + closed.message);
            return proj;
        }
        PETIT_DBG_LOG(ctx, "[REPROBE] closed_miss succ=" + std::to_string(closed.succeeded ? 1 : 0) +
                               " state=" + std::to_string(static_cast<int>(closed.final_state)) +
                               " pans=" + std::to_string(closed.pan_steps) +
                               " s=" + std::to_string(closed.elapsed_seconds) +
                               " ncc=" + std::to_string(reg_ncc) +
                               " msg=" + closed.message +
                               " phone_name=" + std::to_string(phone_profile_name.empty() ? 0 : 1));
        // 单人岛容错：无论名字来自历史缓存还是手机顶栏，若单帧 M 图小字 OCR 认歪导致严格匹配失败，
        // 仅在末帧确认为唯一单候选（严防多人误锁他人）时退避到匿名几何闭环，且强制标记 identity_confirmed=false。
        if (!effective_name.empty() && !timed_out() && !closed.frame.empty()) {
            const auto anon_check = locate_map_player(
                closed.frame.view(), {}, {}, /*enable_global_fallback=*/true, std::nullopt, meta.display_name);
            PETIT_DBG_LOG(ctx, "[REPROBE] anon_check dets=" + std::to_string(anon_check.all_detections.size()));
            if (anon_check.all_detections.size() == 1u) {
                const double fb_deadline =
                    ctx.clock ? std::min(reprobe_deadline, ctx.clock->now_s() + 6.0) : reprobe_deadline;
                const auto closed_fb = locate_player_on_map_closed_loop(
                    ctx, {}, 10, /*ensure_map_open=*/false, /*close_on_finish=*/false,
                    /*enable_ocr=*/false, 0.24, /*zoom_max_after_found=*/true,
                    meta.display_name, fb_deadline);
                if (closed_fb.succeeded && !closed_fb.frame.empty()) {
                    const auto anon_after = locate_map_player(
                        closed_fb.frame.view(), {}, {}, /*enable_global_fallback=*/true, std::nullopt, meta.display_name);
                    double fb_ncc = 0.0;
                    if (anon_after.all_detections.size() <= 1u) {
                        if (auto proj_fb = project_closed_result(closed_fb, /*force_unverified_identity=*/true, &fb_ncc);
                            proj_fb.has_value()) {
                            PETIT_DBG_LOG(ctx, "[REPROBE] anon_ok pans=" + std::to_string(closed_fb.pan_steps) +
                                                   " s=" + std::to_string(closed_fb.elapsed_seconds) +
                                                   " ncc=" + std::to_string(fb_ncc));
                            return proj_fb;
                        }
                    }
                    PETIT_DBG_LOG(ctx, "[REPROBE] anon_miss dets_after=" + std::to_string(anon_after.all_detections.size()) +
                                           " ncc=" + std::to_string(fb_ncc));
                }
            }
        }
        if (timed_out() ||
            (closed.final_state == MapPlayerLocateState::NotFound &&
             (closed.pan_steps >= 10 || closed.message == "sweep_all_stalled"))) {
            PETIT_DBG_LOG(ctx, timed_out() ? "[REPROBE] timeout_exit" : "[REPROBE] sweep_not_found_exit");
            return std::nullopt;
        }
        if (!ensure_max_map_zoom(ctx, reprobe_deadline) || timed_out()) return std::nullopt;
    } else {
        if (timed_out()) return std::nullopt;
        if (!ensure_min_map_zoom(ctx, assume_min_zoom, grace_s) || timed_out()) return std::nullopt;
    }
    const auto name_cb = make_name_ocr_cb(ctx);
    const auto full_cb = make_full_ocr_cb(ctx);
    const int fw = ctx.mapper->frame_width();
    const int fh = ctx.mapper->frame_height();

    auto drag_map_controlled = [&](int x0, int y0, int x1, int y1, int dur_ms) {
        swipe_controlled_no_inertia(ctx, x0, y0, x1, y1, std::max(dur_ms, 140), 10, 0.07, 360);
    };

    auto inspect_frame = [&](bool is_panned) -> std::pair<AdaptivePlayerLocateResult, Image> {
        auto cap = ctx.frames->capture();
        if (!cap.ok() || cap.value.empty()) return {{}, {}};
        const bool same_frame_space =
            !is_panned && !meta.use_spherical_unwarp && !meta.flat_max_zoom && !meta.terrain_only &&
            !pano_bgr.empty() && pano_bgr.width() == cap.value.width() && pano_bgr.height() == cap.value.height();
        const std::optional<Vec2d> screen_pred =
            same_frame_space ? std::optional<Vec2d>(pred_pano_px) : std::nullopt;
        auto res = locate_player_adaptive(cap.value.view(), name_cb, full_cb,
                                          effective_name, meta.display_name,
                                          calib.arrow_foot_offset_px, screen_pred);
        return {std::move(res), std::move(cap.value)};
    };

    // 当角色名刚从边框进入视口边缘（或仅见贴边 NameOnly 尚未完整露出下方棕色小方块与橙箭头）时，
    // 再向视口内侧轻拉一步，确保名字彻底脱离边框后再读小方块位置与箭头方向。
    auto settle_into_inner_viewport_and_project =
        [&](Image fr, AdaptivePlayerLocateResult res, bool allow_pull) -> std::optional<PlayerArrowHit> {
        if (!res.found || fr.empty()) return std::nullopt;
        bool is_full = false;
        const Rect act = pl_detail::active_16_9_frame_rect(fr.view(), std::nullopt, &is_full);
        const Rect vp = pl_detail::viewport_rect_for_frame(act, is_full);
        const double sc = std::max(0.5, static_cast<double>(act.h) / 720.0);
        const double mx = 115.0 * sc;
        const double my = 84.0 * sc;
        const Vec2d fp = res.player.foot_px;
        const bool near_border =
            is_full &&
            (res.player.tier == PlayerLocateTier::NameOnly ||
             fp.x < vp.x + mx || fp.x > vp.right() - mx ||
             fp.y < vp.y + my || fp.y > vp.bottom() - my);
        if (allow_pull && near_border && !ctx.should_stop()) {
            const int cx = act.x + act.w / 2;
            const int cy = act.y + static_cast<int>(std::lround(act.h * (295.0 / 720.0)));
            const double dx = std::clamp(static_cast<double>(cx) - fp.x, -220.0 * sc, 220.0 * sc);
            const double dy = std::clamp(static_cast<double>(cy) - fp.y, -160.0 * sc, 160.0 * sc);
            if (std::hypot(dx, dy) >= 28.0 * sc) {
                const int x1 = std::clamp(cx + static_cast<int>(std::lround(dx * 0.75)),
                                          act.x + 40, act.right() - 40);
                const int y1 = std::clamp(cy + static_cast<int>(std::lround(dy * 0.75)),
                                          act.y + 90, act.bottom() - 150);
                drag_map_controlled(cx, cy, x1, y1, 280);
                sleep_interruptible(ctx, 0.24);
                auto [res2, fr2] = inspect_frame(/*is_panned=*/true);
                if (res2.found && !fr2.empty()) {
                    if (auto hit2 = project_map_hit_to_pano_px(fr2.view(), res2.player, pano_bgr, meta, pred_pano_px);
                        hit2.has_value()) {
                        return hit2;
                    }
                }
            }
        }
        return project_map_hit_to_pano_px(fr.view(), res.player, pano_bgr, meta, pred_pano_px);
    };

    // 选取离屏跟随方向：优先使用经昵称确认的 identity_match_index，防止多玩家离屏时顺他人高置信首项滑偏。
    auto pick_offscreen_dir = [&](const AdaptivePlayerLocateResult& r) -> std::optional<Vec2d> {
        if (!r.offscreen || r.offscreen_hits.empty()) return std::nullopt;
        if (r.identity_match_index.has_value() && *r.identity_match_index < r.offscreen_hits.size()) {
            return r.offscreen_hits[*r.identity_match_index].dir_xy;
        }
        if (!effective_name.empty()) {
            if (r.offscreen_hits.size() != 1u || !r.offscreen_hits.front().matched_name.empty()) {
                return std::nullopt;
            }
        }
        return r.offscreen_hits.front().dir_xy;
    };

    // 顺着名字旁边的白色离屏小箭头持续滑向名字（最大放大 '+' 下跨度更大，步数提升至 14 步），直到名字进入屏幕内部露出小方块。
    auto follow_offscreen = [&](Vec2d init_dir) -> std::optional<PlayerArrowHit> {
        Vec2d cur_dir = init_dir;
        std::optional<Vec2d> prev_dir;
        std::vector<MapSwipeCmd> executed;
        for (int step = 0; step < 14 && !timed_out(); ++step) {
            if (prev_dir.has_value() && (prev_dir->x * cur_dir.x + prev_dir->y * cur_dir.y) <= -0.5) break;
            const MapSwipeCmd sw = compute_offscreen_follow_swipe(cur_dir, fw, fh);
            if (std::hypot(static_cast<double>(sw.to.x - sw.from.x),
                           static_cast<double>(sw.to.y - sw.from.y)) < 8.0) {
                break;
            }
            drag_map_controlled(sw.from.x, sw.from.y, sw.to.x, sw.to.y, sw.duration_ms);
            executed.push_back(sw);
            sleep_interruptible(ctx, 0.24);
            if (timed_out()) break;
            auto [res, fr] = inspect_frame(/*is_panned=*/true);
            if (res.found) {
                if (auto hit = settle_into_inner_viewport_and_project(std::move(fr), std::move(res), true);
                    hit.has_value()) {
                    return hit;
                }
            }
            const auto next_dir = pick_offscreen_dir(res);
            if (!next_dir.has_value()) break;
            prev_dir = cur_dir;
            cur_dir = *next_dir;
        }
        for (auto it = executed.rbegin(); it != executed.rend() && !timed_out(); ++it) {
            drag_map_controlled(it->to.x, it->to.y, it->from.x, it->from.y, 260);
            sleep_interruptible(ctx, 0.18);
        }
        return std::nullopt;
    };

    auto sweep = [&](const std::vector<MapSwipeCmd>& swipes, double wait_s) -> std::optional<PlayerArrowHit> {
        for (const auto& sw : swipes) {
            if (timed_out()) return std::nullopt;
            drag_map_controlled(sw.from.x, sw.from.y, sw.to.x, sw.to.y, sw.duration_ms);
            sleep_interruptible(ctx, wait_s);
            if (timed_out()) return std::nullopt;
            auto [res, fr] = inspect_frame(/*is_panned=*/true);
            if (res.found) {
                if (auto hit = settle_into_inner_viewport_and_project(std::move(fr), std::move(res), true);
                    hit.has_value()) {
                    return hit;
                }
            }
            if (const auto off_dir = pick_offscreen_dir(res); off_dir.has_value() && !timed_out()) {
                if (auto hit = follow_offscreen(*off_dir); hit.has_value()) {
                    return hit;
                }
            }
        }
        return std::nullopt;
    };

    auto [res0, fr0] = inspect_frame(/*is_panned=*/false);
    if (res0.found) {
        if (auto hit = settle_into_inner_viewport_and_project(std::move(fr0), std::move(res0), !pano_bgr.empty());
            hit.has_value()) {
            return hit;
        }
    }
    if (const auto off_dir0 = pick_offscreen_dir(res0); off_dir0.has_value()) {
        if (auto hit = follow_offscreen(*off_dir0); hit.has_value()) {
            return hit;
        }
    }

    // 名字导向搜索（兼容 1 字超短昵称 Issue #5 与 1600x720 去黑边活跃视口）：
    // 把边框附近的名字拖到 16:9 视口内侧中央，露出下方的棕色角色小方块与箭头方向。
    if (!effective_name.empty() && full_cb && fw > 0 && fh > 0) {
        const std::string want = pl_detail::clean_name_token(effective_name, {}, /*allow_single_char=*/true);
        for (int step = 0; step < 8 && !want.empty() && !timed_out(); ++step) {
            auto cap = ctx.frames->capture();
            if (!cap.ok() || cap.value.empty()) break;
            bool is_full = false;
            const Rect act = pl_detail::active_16_9_frame_rect(cap.value.view(), std::nullopt, &is_full);
            const Rect vp = pl_detail::viewport_rect_for_frame(act, is_full);
            const Point center{act.x + act.w / 2, act.y + static_cast<int>(std::lround(act.h * (295.0 / 720.0)))};
            const auto hits = full_cb(cap.value.view(), vp);
            std::optional<Rect> label;
            double best_sim = 0.0;
            for (const auto& h : hits) {
                if (h.box.w < 5 || h.box.h < 5) continue;
                if (h.score > 0.0 && h.score < 0.42) continue;
                const std::string cleaned =
                    pl_detail::clean_name_token(h.text, meta.display_name, /*allow_single_char=*/true);
                if (cleaned.empty()) continue;
                const double sim = pl_detail::fuzzy_name_sim(cleaned, want);
                if (sim >= 0.60 && sim > best_sim) {
                    best_sim = sim;
                    label = h.box;
                }
            }
            if (!label.has_value()) break;
            const Point lc{label->x + label->w / 2, label->y + label->h / 2};
            const double dx = center.x - lc.x;
            const double dy = center.y - lc.y;
            if (std::hypot(dx, dy) < 52.0) {
                auto [res, fr] = inspect_frame(/*is_panned=*/true);
                if (res.found) {
                    if (auto hit = settle_into_inner_viewport_and_project(std::move(fr), std::move(res), false);
                        hit.has_value()) {
                        return hit;
                    }
                }
                break;
            }
            const double seg = 220.0;
            const double len = std::hypot(dx, dy);
            const double k = std::min(1.0, seg / len);
            const int x0 = center.x;
            const int y0 = center.y;
            const int x1 = std::clamp(x0 + static_cast<int>(std::lround(dx * k)), act.x + 36, act.right() - 36);
            const int y1 = std::clamp(y0 + static_cast<int>(std::lround(dy * k)), act.y + 92, act.bottom() - 140);
            drag_map_controlled(x0, y0, x1, y1, 290);
            sleep_interruptible(ctx, 0.26);
            auto [res, fr] = inspect_frame(/*is_panned=*/true);
            if (res.found) {
                if (auto hit = settle_into_inner_viewport_and_project(std::move(fr), std::move(res), true);
                    hit.has_value()) {
                    return hit;
                }
            }
        }
    }

    if (auto hit = sweep(plan_directed_map_swipes({predicted_pose.x, predicted_pose.y}, meta, fw, fh), 0.30);
        hit.has_value()) {
        return hit;
    }

    // 底部友邻头像栏遮挡防护：玩家位于南半区/赶海浅滩时，首帧常被底部头像栏 (y=560..720) 盖住；
    // 先向南轻滑 1~2 步（手指上滑把南部海滩/赶海区推到屏幕中央）再回退慢速螺旋扫图。
    if (fw > 0 && fh > 0 && !ctx.should_stop()) {
        const std::vector<MapSwipeCmd> south_reveal = {
            {{fw / 2, fh * 70 / 100}, {fw / 2, fh * 22 / 100}, 320},
            {{fw / 2, fh * 70 / 100}, {fw / 2, fh * 22 / 100}, 320},
        };
        if (auto hit = sweep(south_reveal, 0.32); hit.has_value()) {
            return hit;
        }
    }

    const int est_rows = (meta.pano_h > 0 && fh > 0) ? std::max(3, (meta.pano_h + fh - 1) / fh) : 3;
    const int est_cols = (meta.pano_w > 0 && fw > 0) ? std::max(3, (meta.pano_w + fw - 1) / fw) : 3;
    const auto [clamped_r, clamped_c] = clamp_reprobe_grid(est_rows, est_cols);
    const int max_rings = std::clamp(std::max(clamped_r, clamped_c) / 2, 1, 4);
    return sweep(plan_spiral_map_swipes(max_rings, fw, fh), 0.28);
}

std::uint64_t hash_target_key_fnv1a(std::string_view raw) noexcept {
    std::uint64_t h = 14695981039346656037ULL;
    for (const char ch : raw) {
        h ^= static_cast<std::uint64_t>(static_cast<unsigned char>(ch));
        h *= 1099511628211ULL;
    }
    return h;
}

void remember_session_anchor(std::string_view island_id, std::uint64_t key_hash, TileCoord tile) {
    if (island_id.empty()) return;
    auto& store = anchor_store();
    std::lock_guard<std::mutex> lock(store.mu);
    const AnchorKey key{hash_target_key_fnv1a(island_id), key_hash};
    if (store.entries.size() >= kMaxSessionAnchors && store.entries.find(key) == store.entries.end()) {
        store.entries.clear();
    }
    store.entries[key] = tile;
}

std::optional<TileCoord> lookup_session_anchor(std::string_view island_id, std::uint64_t key_hash) {
    if (island_id.empty()) return std::nullopt;
    auto& store = anchor_store();
    std::lock_guard<std::mutex> lock(store.mu);
    const auto it = store.entries.find({hash_target_key_fnv1a(island_id), key_hash});
    return (it != store.entries.end()) ? std::optional<TileCoord>(it->second) : std::nullopt;
}

void clear_session_anchors() {
    auto& store = anchor_store();
    std::lock_guard<std::mutex> lock(store.mu);
    store.entries.clear();
}

} // namespace petit::nav
