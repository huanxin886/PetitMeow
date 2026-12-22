#include "petit/tasks_v2.hpp"
#include "../task_internal.hpp"
#include "rhythm_session.hpp"

#include <algorithm>
#include <cmath>
#include <cstdint>
#include <optional>
#include <string>
#include <string_view>
#include <vector>

#include "petit/common/math/angle.hpp"
#include "petit/json_lite.hpp"
#include "petit/pitch_control.hpp"
#include "petit/rhythm_audio.hpp"
#include "petit/rhythm_sign.hpp"
#include "petit/virtual_joystick.hpp"
#include "petit/zh_text.hpp"

namespace petit {

namespace {

std::string compact_zh_ocr(std::string_view raw) {
    std::string no_ws;
    no_ws.reserve(raw.size());
    for (unsigned char ch : raw) {
        if (ch != ' ' && ch != '\t' && ch != '\r' && ch != '\n') {
            no_ws.push_back(static_cast<char>(ch));
        }
    }
    return normalize_zh_ocr(no_ws);
}

Point map_ref_point(const CoordMapper& mapper, double x720, double y720) {
    const double sx = static_cast<double>(mapper.frame_width()) / 1280.0;
    const double sy = static_cast<double>(mapper.frame_height()) / 720.0;
    return Point{
        static_cast<int>(std::lround(x720 * sx)),
        static_cast<int>(std::lround(y720 * sy)),
    };
}

Image brighten_frame(const ImageView& src, double alpha = 1.35) {
    if (src.empty()) return {};
    Image out(src.width(), src.height(), src.channels());
    for (int y = 0; y < src.height(); ++y) {
        const auto* srow = src.row(y);
        auto* drow = out.row(y);
        const int n = src.width() * src.channels();
        for (int i = 0; i < n; ++i) {
            const int v = static_cast<int>(std::lround(static_cast<double>(srow[i]) * alpha));
            drow[i] = static_cast<std::uint8_t>(std::clamp(v, 0, 255));
        }
    }
    return out;
}

std::vector<OcrHit> run_full_ocr(TaskContext& ctx, const ImageView& frame) {
    if (!ctx.ocr || frame.empty()) return {};
    return ctx.ocr->recognize(frame, Rect{0, 0, frame.width(), frame.height()});
}

bool tap_box_center(TaskContext& ctx, const OcrHit& box) {
    if (!ctx.touch) return false;
    const int cx = box.box.x + box.box.w / 2;
    const int cy = box.box.y + box.box.h / 2;
    return ctx.touch->click(cx, cy);
}

std::optional<Point> find_side_early_vote_accept_button(const ImageView& frame_bgr,
                                                        const OcrHit& vote_hit) {
    if (frame_bgr.empty() || frame_bgr.channels() < 3) return std::nullopt;
    const int cy = vote_hit.box.y + vote_hit.box.h / 2;
    const double sx = static_cast<double>(frame_bgr.width()) / 1280.0;
    const double sy = static_cast<double>(frame_bgr.height()) / 720.0;
    const int rx = std::clamp(static_cast<int>(std::lround(1180.0 * sx)), 0, frame_bgr.width() - 1);
    const int rw = std::clamp(static_cast<int>(std::lround(100.0 * sx)), 1, frame_bgr.width() - rx);
    const int top = std::clamp(cy - static_cast<int>(std::lround(65.0 * sy)), 0, frame_bgr.height() - 1);
    const int bottom = std::clamp(cy + static_cast<int>(std::lround(50.0 * sy)), top + 1, frame_bgr.height());
    const Rect roi{rx, top, rw, bottom - top};
    const ImageView sub = frame_bgr.subview(roi);
    if (sub.empty()) return std::nullopt;

    const Image hsv = bgr_to_hsv(sub);
    Image mask(hsv.width(), hsv.height(), 1);
    for (int y = 0; y < hsv.height(); ++y) {
        const auto* srow = hsv.row(y);
        auto* mrow = mask.row(y);
        for (int x = 0; x < hsv.width(); ++x) {
            const std::uint8_t h = srow[x * 3 + 0];
            const std::uint8_t s = srow[x * 3 + 1];
            const std::uint8_t v = srow[x * 3 + 2];
            mrow[x] = (h >= 15 && h <= 44 && s >= 65 && v >= 100) ? 255 : 0;
        }
    }
    const auto comps = connected_components(mask.view());
    const double min_dim = 25.0 * std::min(sx, sy);
    const double max_dim = 85.0 * std::max(sx, sy);
    const double max_dy = 30.0 * sy;
    for (const auto& c : comps) {
        if (c.w < min_dim || c.w > max_dim || c.h < min_dim || c.h > max_dim) continue;
        const double ratio = static_cast<double>(c.w) / static_cast<double>(std::max(1, c.h));
        if (ratio < 0.4 || ratio > 1.6) continue;
        if (static_cast<double>(c.area) < 0.6 * static_cast<double>(c.w * c.h)) continue;
        const double by = static_cast<double>(top + c.y) + static_cast<double>(c.h) * 0.5;
        if (std::abs(by - static_cast<double>(cy)) > max_dy) continue;
        const int bx = rx + c.x + c.w / 2;
        return Point{bx, static_cast<int>(std::lround(by))};
    }
    return std::nullopt;
}

bool is_main_world_frame(TaskContext& ctx, const ImageView& frame) {
    if (frame.empty() || !ctx.mapper) return false;
    // 移动端主世界 HUD 检测：左下摇杆可见或顶部时间/界面正常且非结算/对话界面。
    if (VirtualJoystick::detect_hud_joystick_center(frame, *ctx.mapper).has_value()) {
        return true;
    }
    return CoordMapper::has_visible_central_content(frame);
}

bool accept_confirm_prompt(TaskContext& ctx, const RhythmChallengeScreen& screen) {
    const Rect body{350, 235, 580, 165};
    const Rect buttons{400, 395, 500, 110};
    const OcrHit* button = nullptr;
    std::string prompt_name;
    if (const auto* req = screen.find_any({"加入挑战", "发起节奏挑战"}, body)) {
        button = screen.find_any({"确认", "确定", "加入"}, buttons, /*exact_match=*/true);
        prompt_name = (compact_zh_ocr(req->text).find("加入") != std::string::npos) ? "加入已有队伍" : "发起节奏挑战";
    } else if (screen.find_any({"提前开始"}, body)) {
        button = screen.find_any({"是的", "同意", "确认", "确定"}, buttons, /*exact_match=*/true);
        prompt_name = "提前开始";
    } else {
        return false;
    }
    if (button != nullptr) {
        detail::emit_info(ctx, "正在确认" + prompt_name + "。");
        tap_box_center(ctx, *button);
        if (ctx.clock) ctx.clock->sleep_s(0.5);
    } else {
        if (ctx.clock) ctx.clock->sleep_s(0.2);
    }
    return true;
}

bool select_first_song_easy(TaskContext& ctx, const ImageView& frame, const RhythmChallengeScreen& screen) {
    const auto* track = screen.find_exact_or_sub("星空漫游指北", Rect{75, 80, 445, 565});
    const auto* easy = screen.find_exact_or_sub("简单节奏", Rect{530, 610, 220, 110});
    const auto* confirm = screen.find_exact_or_sub("确认报名", Rect{960, 595, 320, 125});
    if (track == nullptr) {
        if (ctx.touch && ctx.mapper) {
            const Point p1 = map_ref_point(*ctx.mapper, 300, 210);
            const Point p2 = map_ref_point(*ctx.mapper, 300, 510);
            ctx.touch->swipe(p1.x, p1.y, p2.x, p2.y, 450);
        }
        return false;
    }
    if (!is_rhythm_yellow_selected(frame, track->box)) {
        tap_box_center(ctx, *track);
        return false;
    }
    if (easy != nullptr && !is_rhythm_yellow_selected(frame, easy->box)) {
        tap_box_center(ctx, *easy);
        return false;
    }
    if (easy != nullptr && confirm != nullptr) {
        detail::emit_info(ctx, "正在报名《星空漫游指北》简单难度。");
        return tap_box_center(ctx, *confirm);
    }
    return false;
}

} // namespace

std::optional<int> RhythmChallengeConfig::parse_positive_1_9999(std::string_view text) {
    if (text.empty() || text.size() > 4) return std::nullopt;
    if (text[0] < '1' || text[0] > '9') return std::nullopt;
    int value = 0;
    for (char c : text) {
        if (c < '0' || c > '9') return std::nullopt;
        value = value * 10 + (c - '0');
    }
    if (value < 1 || value > 9999) return std::nullopt;
    return value;
}

RhythmChallengeConfig RhythmChallengeConfig::from_json(std::string_view json_text, std::string* error_out) {
    RhythmChallengeConfig cfg{};
    if (json_text.empty()) return cfg;
    auto parsed = parse_json(json_text);
    if (!parsed.ok() || !parsed.value.is_object()) {
        if (error_out) *error_out = "无效的 JSON 参数";
        return cfg;
    }
    const auto& o = parsed.value;
    auto parse_field = [&](const char* key, int& target) -> bool {
        const auto* v = o.find(key);
        if (!v) return true;
        if (v->is_number()) {
            const double d = v->as_double(-1.0);
            const int iv = static_cast<int>(std::lround(d));
            if (std::abs(d - static_cast<double>(iv)) > 1e-6 || iv < 1 || iv > 9999) {
                if (error_out) *error_out = std::string(key) + " 需为 1~9999 的正整数";
                return false;
            }
            target = iv;
            return true;
        }
        if (v->is_string()) {
            auto parsed_int = parse_positive_1_9999(v->as_string());
            if (!parsed_int.has_value()) {
                if (error_out) *error_out = std::string(key) + " 需为 1~9999 的正整数";
                return false;
            }
            target = *parsed_int;
            return true;
        }
        if (error_out) *error_out = std::string(key) + " 需为 1~9999 的正整数";
        return false;
    };

    if (!parse_field("rounds", cfg.rounds)) return cfg;
    if (!parse_field("interval", cfg.interval_s)) return cfg;
    if (const auto* v = o.find("interval_s"); v != nullptr) {
        if (!parse_field("interval_s", cfg.interval_s)) return cfg;
    }
    if (const auto* v = o.find("replay_bias_ms"); v && v->is_number()) {
        cfg.replay_bias_ms = std::clamp(v->as_int(-15), -100, 100);
    }
    if (const auto* v = o.find("enable_rhythm_audio"); v && v->is_bool()) {
        cfg.enable_rhythm_audio = v->as_bool();
    }
    if (const auto* v = o.find("skip_pitch_init"); v && v->is_bool()) {
        cfg.skip_pitch_init = v->as_bool();
    }
    return cfg;
}

RhythmChallengeScreen::RhythmChallengeScreen(const CoordMapper& mapper, const std::vector<OcrHit>& hits)
    : frame_w_(std::max(1, mapper.frame_width())),
      frame_h_(std::max(1, mapper.frame_height())) {
    hits_.reserve(hits.size());
    for (const auto& h : hits) {
        hits_.push_back(NormHit{compact_zh_ocr(h.text), h});
    }
}

Rect RhythmChallengeScreen::map_ref_roi(const Rect& ref_roi_720) const {
    const double sx = static_cast<double>(frame_w_) / 1280.0;
    const double sy = static_cast<double>(frame_h_) / 720.0;
    return Rect{
        static_cast<int>(std::floor(static_cast<double>(ref_roi_720.x) * sx)),
        static_cast<int>(std::floor(static_cast<double>(ref_roi_720.y) * sy)),
        static_cast<int>(std::ceil(static_cast<double>(ref_roi_720.w) * sx)),
        static_cast<int>(std::ceil(static_cast<double>(ref_roi_720.h) * sy)),
    };
}

const OcrHit* RhythmChallengeScreen::find_exact_or_sub(std::string_view pattern, const Rect& ref_roi_720) const {
    return find_any({pattern}, ref_roi_720, /*exact_match=*/false);
}

const OcrHit* RhythmChallengeScreen::find_any(const std::vector<std::string_view>& keywords,
                                              const Rect& ref_roi_720,
                                              bool exact_match) const {
    const Rect roi = map_ref_roi(ref_roi_720);
    for (const auto& item : hits_) {
        const int cx = item.box.box.x + item.box.box.w / 2;
        const int cy = item.box.box.y + item.box.box.h / 2;
        if (cx < roi.x || cx >= roi.x + roi.w || cy < roi.y || cy >= roi.y + roi.h) {
            continue;
        }
        for (std::string_view kw : keywords) {
            if (exact_match ? (item.text == kw) : (item.text.find(kw) != std::string::npos)) {
                return &item.box;
            }
        }
    }
    return nullptr;
}

std::optional<int> RhythmChallengeScreen::seats() const {
    const Rect roi = map_ref_roi(Rect{0, 0, 330, 80});
    for (const auto& item : hits_) {
        const int cx = item.box.box.x + item.box.box.w / 2;
        const int cy = item.box.box.y + item.box.box.h / 2;
        if (cx < roi.x || cx >= roi.x + roi.w || cy < roi.y || cy >= roi.y + roi.h) {
            continue;
        }
        const std::string& t = item.text;
        for (std::size_t i = 0; i < t.size(); ++i) {
            if (t[i] >= '1' && t[i] <= '4') {
                // 匹配 "[1-4]/4" 或全角 "[1-4]／4"
                if (i + 2 < t.size() && t[i + 1] == '/' && t[i + 2] == '4') {
                    return t[i] - '0';
                }
                if (i + 4 < t.size() &&
                    static_cast<unsigned char>(t[i + 1]) == 0xEF &&
                    static_cast<unsigned char>(t[i + 2]) == 0xBC &&
                    static_cast<unsigned char>(t[i + 3]) == 0x8F &&
                    t[i + 4] == '4') {
                    return t[i] - '0';
                }
            }
        }
    }
    return std::nullopt;
}

const OcrHit* RhythmChallengeScreen::queue_badge() const {
    const Rect roi = map_ref_roi(Rect{0, 0, 330, 80});
    for (const auto& item : hits_) {
        const int cx = item.box.box.x + item.box.box.w / 2;
        const int cy = item.box.box.y + item.box.box.h / 2;
        if (cx < roi.x || cx >= roi.x + roi.w || cy < roi.y || cy >= roi.y + roi.h) {
            continue;
        }
        if (item.text.find("匹配中") != std::string::npos &&
            (item.text.find("/4") != std::string::npos || item.text.find("／4") != std::string::npos)) {
            return &item.box;
        }
    }
    return nullptr;
}

bool RhythmChallengeScreen::queued() const {
    return seats().has_value() ||
           find_exact_or_sub("退出匹配", Rect{0, 490, 300, 180}) != nullptr ||
           find_any({"提前开始"}, Rect{190, 500, 280, 155}, /*exact_match=*/true) != nullptr;
}

const OcrHit* RhythmChallengeScreen::early_vote() const {
    return find_exact_or_sub("是否提前开始", Rect{840, 110, 300, 200});
}

bool RhythmChallengeScreen::result() const {
    return find_exact_or_sub("本场奖励", Rect{470, 365, 480, 125}) != nullptr &&
           find_any({"总成绩", "本场排名"}, Rect{230, 240, 560, 240}) != nullptr;
}

bool RhythmChallengeScreen::stage_intro() const {
    return find_any({"主持人阿莱", "记住我的动作", "正式挑战时间到"}, Rect{350, 140, 580, 250}) != nullptr;
}

bool RhythmChallengeScreen::stage_busy() const {
    return find_any({"舞台清场", "舞台活动中"}, Rect{360, 100, 560, 200}) != nullptr;
}

bool is_rhythm_yellow_selected(const ImageView& frame_bgr, const Rect& box) {
    if (frame_bgr.empty() || frame_bgr.channels() < 3) return false;
    const ImageView sub = frame_bgr.subview(box);
    if (sub.empty()) return false;
    const Image hsv = bgr_to_hsv(sub);
    int yellow_count = 0;
    const int total = hsv.width() * hsv.height();
    if (total <= 0) return false;
    for (int y = 0; y < hsv.height(); ++y) {
        const auto* row = hsv.row(y);
        for (int x = 0; x < hsv.width(); ++x) {
            const std::uint8_t h = row[x * 3 + 0];
            const std::uint8_t s = row[x * 3 + 1];
            const std::uint8_t v = row[x * 3 + 2];
            if (h >= 12 && h <= 41 && s >= 60 && v >= 75) {
                ++yellow_count;
            }
        }
    }
    return static_cast<double>(yellow_count) > static_cast<double>(total) * 0.38;
}

RhythmChallengeResult run_rhythm_challenge(TaskContext& ctx, const RhythmChallengeConfig& cfg) {
    RhythmChallengeResult res{};
    res.rounds_target = cfg.rounds;
    if (!ctx.frames || !ctx.touch || !ctx.clock || !ctx.mapper || !ctx.vision) {
        res.ok = false;
        res.message = "缺少必要依赖";
        return res;
    }
    if (cfg.rounds < 1 || cfg.rounds > 9999 || cfg.interval_s < 1 || cfg.interval_s > 9999) {
        res.ok = false;
        res.message = "节奏挑战参数超出有效范围（1~9999）";
        return res;
    }

    RhythmAudioScope rhythm_audio_scope(cfg.enable_rhythm_audio);
    RhythmAudioRuntime rhythm_audio;
    RhythmChartLibrary fallback_charts;
    const RhythmChartLibrary* chart_lib_ptr = nullptr;
    RhythmSongCardReader rhythm_song_card;
    if (ctx.resolver != nullptr) {
        if (cfg.enable_rhythm_audio) {
            if (auto ar = rhythm_audio.init_from_resolver(*ctx.resolver); ar.ok()) {
                if (!rhythm_audio.library().charts.empty()) {
                    chart_lib_ptr = &rhythm_audio.library();
                }
            }
        }
        if (chart_lib_ptr == nullptr) {
            if (auto lr = RhythmChartLibrary::load_from_resolver(*ctx.resolver); lr.ok() && !lr.value.charts.empty()) {
                fallback_charts = std::move(lr.value);
                chart_lib_ptr = &fallback_charts;
            }
        }
        if (chart_lib_ptr != nullptr) {
            rhythm_song_card.init(*chart_lib_ptr, *ctx.resolver);
        }
    }

    VirtualJoystick stick(*ctx.touch, *ctx.mapper, *ctx.clock);
    RhythmSignSearch sign_search;
    if (ctx.resolver != nullptr) {
        (void)sign_search.load_from_resolver(*ctx.resolver);
    }

    const double bias_s = static_cast<double>(cfg.replay_bias_ms) / 1000.0;
    const double started = ctx.clock->now_s();
    detail::emit_info(ctx, "计划完成 " + std::to_string(cfg.rounds) +
                               " 场节奏挑战，未满员时每 " + std::to_string(cfg.interval_s) + " 秒尝试提前开始。");

    auto init_pitch = [&]() -> bool {
        if (cfg.skip_pitch_init) return true;
        detail::emit_info(ctx, "正在标定镜头并调整至固定俯仰位置 0.60。");
        auto pitch = PitchController::for_task(ctx, stick);
        const auto pr = pitch.set_pitch(cfg.pitch_target_u, /*reanchor=*/false);
        if (!pr.succeeded || std::abs(pr.achieved_u - cfg.pitch_target_u) > cfg.pitch_tolerance_u) {
            detail::emit_warn(ctx, "镜头初始化失败（" + pr.reason + "），请在报名展牌旁重新启动。");
            return false;
        }
        PETIT_DBG_LOG(ctx, "[RHYTHM] pitch_ok achieved=" +
                               std::to_string(static_cast<int>(std::lround(pr.achieved_u * 100.0))) + "%");
        return true;
    };

    auto signup = [&](bool first) -> bool {
        bool need_pitch = first;
        bool search_active = false;
        std::optional<double> submitted_at;
        const double deadline = ctx.clock->now_s() + (first ? cfg.first_signup_timeout_s : cfg.next_signup_timeout_s);
        while (ctx.clock->now_s() < deadline && !ctx.should_stop()) {
            auto cap = ctx.frames->capture();
            if (!cap.ok() || cap.value.empty()) {
                ctx.clock->sleep_s(0.25);
                continue;
            }
            const Image& frame = cap.value;
            if (ctx.vision->rhythm.detect_banner_fast(frame.view(), *ctx.mapper) != RhythmBanner::None) {
                detail::emit_info(ctx, "已直接进入演奏。");
                return true;
            }
            const Image bright = brighten_frame(frame.view(), 1.35);
            if (ctx.vision->rhythm.detect_banner_fast(bright.view(), *ctx.mapper) != RhythmBanner::None) {
                detail::emit_info(ctx, "已直接进入演奏。");
                return true;
            }
            const auto ocr_hits = run_full_ocr(ctx, frame.view());
            RhythmChallengeScreen screen(*ctx.mapper, ocr_hits);
            if (screen.queued()) {
                detail::emit_info(ctx, "已进入匹配，等待队友。");
                return true;
            }
            if (screen.early_vote() != nullptr) {
                return true;
            }
            if (screen.stage_intro()) {
                detail::emit_info(ctx, "已进入舞台，等待演奏提示。");
                return true;
            }
            if (accept_confirm_prompt(ctx, screen)) {
                submitted_at = ctx.clock->now_s();
                continue;
            }
            if (screen.find_exact_or_sub("阿莱代班站牌", Rect{265, 445, 350, 100}) != nullptr) {
                const auto* choice = screen.find_any({"报名参赛", "直接加入", "加入"}, Rect{825, 170, 360, 340}, /*exact_match=*/true);
                if (choice != nullptr) {
                    if (compact_zh_ocr(choice->text).find("加入") != std::string::npos) {
                        detail::emit_info(ctx, "正在加入已有队伍。");
                        if (tap_box_center(ctx, *choice)) {
                            submitted_at = ctx.clock->now_s();
                        }
                    } else {
                        tap_box_center(ctx, *choice);
                    }
                } else if (!submitted_at.has_value()) {
                    const Point pt = map_ref_point(*ctx.mapper, 600, 600);
                    ctx.touch->click(pt.x, pt.y);
                }
            } else if (screen.find_exact_or_sub("选择街舞音乐", Rect{0, 0, 300, 100}) != nullptr) {
                if (select_first_song_easy(ctx, frame.view(), screen)) {
                    PETIT_DBG_LOG(ctx, "[RHYTHM] selected_easy_song");
                    submitted_at = ctx.clock->now_s();
                }
            } else {
                const auto* prompt = screen.find_any({"报名"}, Rect{840, 320, 300, 205}, /*exact_match=*/true);
                const double now = ctx.clock->now_s();
                if (prompt != nullptr && (!submitted_at.has_value() || now - *submitted_at >= 2.0)) {
                    if (need_pitch) {
                        if (!init_pitch()) {
                            return false;
                        }
                        need_pitch = false;
                        continue;
                    }
                    search_active = false;
                    PETIT_DBG_LOG(ctx, "[RHYTHM] tap_signup_prompt");
                    tap_box_center(ctx, *prompt);
                    submitted_at.reset();
                } else if (!submitted_at.has_value() && !first && is_main_world_frame(ctx, frame.view())) {
                    if (!search_active) {
                        sign_search.reset();
                        search_active = true;
                        PETIT_DBG_LOG(ctx, "[RHYTHM] sign_search_start");
                    }
                    const SignMove move = sign_search.next_move(frame.view());
                    if (move.forward > 0.0) {
                        stick.step_move(-common::kPi * 0.5, 1.0, move.forward, /*release_after=*/true);
                    } else if (move.dx != 0) {
                        if (!stick.drag_camera(static_cast<double>(move.dx), 0.0, 8, 0.025, /*resume_move=*/false)) {
                            sign_search.reset();
                        }
                    }
                }
            }
            ctx.clock->sleep_s(0.25);
        }
        if (!ctx.should_stop()) {
            detail::emit_warn(ctx, "报名超时，请检查角色位置、报名交互提示或选曲界面。");
        }
        return false;
    };

    auto match_and_play = [&]() -> bool {
        double now = ctx.clock->now_s();
        const double wait_start = now;
        double next_request = now + static_cast<double>(cfg.interval_s);
        double next_reopen = now + 2.0;
        double last_queue = now;
        double next_ocr = now;
        std::optional<int> last_seats;
        bool was_busy = false;
        bool waiting = false;

        while (!ctx.should_stop()) {
            auto cap = ctx.frames->capture();
            if (!cap.ok() || cap.value.empty()) {
                ctx.clock->sleep_s(0.075);
                continue;
            }
            const Image& frame = cap.value;
            if (rhythm_song_card.ready()) {
                if (rhythm_audio.available()) {
                    if (const auto cue = rhythm_audio.song_card_cue(); cue.has_value()) {
                        rhythm_song_card.note_cue(*cue);
                    }
                }
                (void)rhythm_song_card.poll(frame.view(), ctx.clock->now_s(), *ctx.mapper, ctx.ocr);
            }
            auto banner = ctx.vision->rhythm.detect_banner_fast(frame.view(), *ctx.mapper);
            if (banner == RhythmBanner::None) {
                const Image bright = brighten_frame(frame.view(), 1.35);
                banner = ctx.vision->rhythm.detect_banner_fast(bright.view(), *ctx.mapper);
            }
            if (banner != RhythmBanner::None) {
                PETIT_OP_SPAN(common::OpCategory::Action, "rhythm_play");
                const int wait_seconds = static_cast<int>(ctx.clock->now_s() - wait_start);
                std::optional<SongCard> taken_card;
                if (rhythm_song_card.ready()) {
                    taken_card = rhythm_song_card.take(ctx.clock->now_s());
                }
                const auto end = detail::run_single_rhythm_session(
                    ctx,
                    bias_s,
                    res.bars_replayed,
                    res.notes_played,
                    nullptr,
                    rhythm_audio.available() ? &rhythm_audio : nullptr,
                    taken_card.has_value() ? &*taken_card : nullptr,
                    -0.130,
                    chart_lib_ptr);
                if (end != detail::RhythmSessionEnd::Completed) {
                    detail::emit_warn(ctx, "演奏中断，退出当前节奏挑战。");
                    return false;
                }
                detail::emit_info(ctx, "开场前等待 " + std::to_string(wait_seconds) + " 秒，演奏完成，等待结算。");
                return true;
            }

            now = ctx.clock->now_s();
            if (now >= next_ocr) {
                const auto ocr_hits = run_full_ocr(ctx, frame.view());
                RhythmChallengeScreen screen(*ctx.mapper, ocr_hits);
                next_ocr = now + 1.0;
                if (screen.result()) {
                    return true;
                }
                if (const auto* vote = screen.early_vote()) {
                    if (auto btn = find_side_early_vote_accept_button(frame.view(), *vote)) {
                        const bool clicked = ctx.touch->click(btn->x, btn->y);
                        detail::emit_info(ctx, std::string("节奏挑战：同意队友的提前开始请求") +
                                                   (clicked ? "成功。" : "失败。"));
                    }
                    last_queue = now;
                } else if (accept_confirm_prompt(ctx, screen)) {
                    last_queue = now;
                } else if (screen.queued()) {
                    last_queue = now;
                    waiting = false;
                    const auto seats = screen.seats();
                    if (seats != last_seats) {
                        if (seats.has_value()) {
                            detail::emit_info(ctx, "节奏挑战：匹配人数 " + std::to_string(*seats) + "/4。");
                        }
                        last_seats = seats;
                    }
                    const bool busy = screen.stage_busy();
                    if (busy && !was_busy) {
                        detail::emit_info(ctx, "舞台暂不可用，等待下次提前开始请求。");
                    }
                    was_busy = busy;
                    const auto* start_btn = screen.find_exact_or_sub("提前开始", Rect{190, 500, 280, 155});
                    const auto* exit_btn = screen.find_exact_or_sub("退出匹配", Rect{0, 490, 300, 180});
                    if (start_btn != nullptr || exit_btn != nullptr) {
                        next_reopen = now + 2.0;
                    }
                    if (seats == 4) {
                        next_request = now + static_cast<double>(cfg.interval_s);
                    } else if (!busy && seats.has_value() && start_btn != nullptr && now >= next_request) {
                        const bool clicked = tap_box_center(ctx, *start_btn);
                        detail::emit_info(ctx, std::string("节奏挑战：提前开始点击") +
                                                   (clicked ? "成功" : "失败") + "，未满员时 " +
                                                   std::to_string(cfg.interval_s) + " 秒后重试。");
                        next_request = ctx.clock->now_s() + static_cast<double>(cfg.interval_s);
                    } else if (!busy && seats.has_value() && start_btn == nullptr && exit_btn == nullptr &&
                               now >= next_reopen) {
                        if (const auto* badge = screen.queue_badge()) {
                            tap_box_center(ctx, *badge);
                            next_reopen = now + 3.0;
                        }
                    }
                } else if (now - last_queue > cfg.queue_lost_timeout_s) {
                    detail::emit_warn(ctx, "匹配界面消失后未识别到演奏提示。");
                    return false;
                } else if (last_seats.has_value() && !waiting) {
                    waiting = true;
                    detail::emit_info(ctx, "匹配界面已关闭，等待演奏提示。");
                }
            }
            ctx.clock->sleep_s(0.075);
        }
        return false;
    };

    auto settle = [&]() -> bool {
        const double deadline = ctx.clock->now_s() + cfg.settle_timeout_s;
        bool dismissed = false;
        while (ctx.clock->now_s() < deadline && !ctx.should_stop()) {
            auto cap = ctx.frames->capture();
            if (!cap.ok() || cap.value.empty()) {
                ctx.clock->sleep_s(0.4);
                continue;
            }
            const auto ocr_hits = run_full_ocr(ctx, cap.value.view());
            RhythmChallengeScreen screen(*ctx.mapper, ocr_hits);
            if (screen.result()) {
                const Point pt = map_ref_point(*ctx.mapper, 980, 590);
                dismissed = ctx.touch->click(pt.x, pt.y) || dismissed;
            } else if (dismissed && is_main_world_frame(ctx, cap.value.view())) {
                return true;
            }
            ctx.clock->sleep_s(0.4);
        }
        return false;
    };

    for (int i = 0; i < cfg.rounds && !ctx.should_stop(); ++i) {
        PETIT_OP_ROUND(ctx);
        PETIT_OP_SPAN(common::OpCategory::Action, "rhythm_round");
        const double round_start = ctx.clock->now_s();
        detail::emit_info(ctx, "节奏挑战 " + std::to_string(i + 1) + "/" + std::to_string(cfg.rounds) + "：正在报名。");
        if (!signup(i == 0)) {
            break;
        }
        if (!match_and_play()) {
            break;
        }
        if (!settle()) {
            detail::emit_warn(ctx, "未能确认结算页已关闭，本场未计数。");
            break;
        }
        ++res.rounds_completed;
        const int dur = static_cast<int>(ctx.clock->now_s() - round_start);
        detail::emit_ok(ctx, "已关闭节奏挑战结算页，完成 " + std::to_string(res.rounds_completed) + "/" +
                                 std::to_string(cfg.rounds) + " 场，本场用时 " + std::to_string(dur) + " 秒。");
    }

    const int total_s = static_cast<int>(ctx.clock->now_s() - started);
    const int mins = total_s / 60;
    const int secs = total_s % 60;
    res.ok = (res.rounds_completed == cfg.rounds);
    res.message = "节奏挑战共完成 " + std::to_string(res.rounds_completed) + "/" + std::to_string(cfg.rounds) +
                  " 场，用时 " + std::to_string(mins) + " 分 " + std::to_string(secs) + " 秒";
    return res;
}

} // namespace petit
