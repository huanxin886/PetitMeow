#include "petit/music_play.hpp"

#include <algorithm>
#include <array>
#include <cmath>
#include <cstdint>
#include <limits>
#include <optional>
#include <string>
#include <string_view>
#include <utility>
#include <vector>

#include "petit/common/runtime/timing.hpp"
#include "petit/common/text/ascii_str.hpp"
#include "petit/json_lite.hpp"

namespace petit {

namespace {

constexpr double kStopPollSliceS = 0.015;
constexpr int kMusicTouchContact = 0;

struct ScopedTouchReleaseGuard {
    TouchGuard* touch = nullptr;

    explicit ScopedTouchReleaseGuard(TouchGuard* target) noexcept : touch(target) {}

    ~ScopedTouchReleaseGuard() noexcept {
        if (touch != nullptr) {
            touch->release_all();
        }
    }

    ScopedTouchReleaseGuard(const ScopedTouchReleaseGuard&) = delete;
    ScopedTouchReleaseGuard& operator=(const ScopedTouchReleaseGuard&) = delete;
};

std::optional<int> extract_strict_int(const JsonValue& v) noexcept {
    if (!v.is_number()) {
        return std::nullopt;
    }
    const double d = v.as_double(std::numeric_limits<double>::quiet_NaN());
    if (!std::isfinite(d)) {
        return std::nullopt;
    }
    const double rounded = std::round(d);
    if (std::abs(d - rounded) > 1e-6) {
        return std::nullopt;
    }
    if (rounded < static_cast<double>(std::numeric_limits<int>::min()) ||
        rounded > static_cast<double>(std::numeric_limits<int>::max())) {
        return std::nullopt;
    }
    return static_cast<int>(rounded);
}

std::optional<char> extract_key_char(const JsonValue& v) noexcept {
    if (v.is_string()) {
        const std::string_view trimmed = common::trim_ascii_view(v.as_string());
        if (trimmed.size() != 1u) {
            return std::nullopt;
        }
        const char k = normalize_music_key(trimmed[0]);
        return (k != '\0') ? std::optional<char>(k) : std::nullopt;
    }
    if (v.is_number()) {
        const auto deg = extract_strict_int(v);
        if (!deg.has_value() || *deg < 1 || *deg > 7) {
            return std::nullopt;
        }
        const char k = normalize_music_key(static_cast<char>('0' + *deg));
        return (k != '\0') ? std::optional<char>(k) : std::nullopt;
    }
    return std::nullopt;
}

bool parse_custom_key_anchors(const JsonValue& coords_obj,
                              std::array<MusicKeyAnchor720, 7>& anchors_out,
                              std::string& error_out) {
    if (!coords_obj.is_object()) {
        error_out = "key_coords must be a JSON object";
        return false;
    }
    for (const auto& [raw_key, val] : coords_obj.as_object()) {
        const std::string_view trimmed = common::trim_ascii_view(raw_key);
        if (trimmed.size() != 1u) {
            error_out = "key_coords contains invalid key name";
            return false;
        }
        const char norm = normalize_music_key(trimmed[0]);
        const int idx = music_key_index(norm);
        if (idx < 0) {
            error_out = "key_coords contains unsupported note key";
            return false;
        }
        double x = 0.0;
        double y = 0.0;
        if (val.is_array() && val.as_array().size() == 2u &&
            val.as_array()[0].is_number() && val.as_array()[1].is_number()) {
            x = val.as_array()[0].as_double(-1.0);
            y = val.as_array()[1].as_double(-1.0);
        } else if (val.is_object()) {
            const auto* vx = val.find("x");
            const auto* vy = val.find("y");
            if (!vx || !vy || !vx->is_number() || !vy->is_number()) {
                error_out = "key_coords entry requires numeric x and y";
                return false;
            }
            x = vx->as_double(-1.0);
            y = vy->as_double(-1.0);
        } else {
            error_out = "key_coords entry must be [x, y] or {x, y}";
            return false;
        }
        if (!std::isfinite(x) || !std::isfinite(y) || x < 0.0 || x > 1280.0 || y < 0.0 || y > 720.0) {
            error_out = "key_coords coordinates out of 1280x720 bounds";
            return false;
        }
        anchors_out[static_cast<std::size_t>(idx)] = MusicKeyAnchor720{norm, x, y};
    }
    return true;
}

bool sleep_until_monotonic(TaskContext& ctx, double target_s) noexcept {
    if (ctx.should_stop()) {
        return false;
    }
    if (ctx.clock == nullptr || !std::isfinite(target_s)) {
        return !ctx.should_stop();
    }
    const double now_s = ctx.clock->now_s();
    const double rem_s = target_s - now_s;
    if (!std::isfinite(rem_s) || rem_s <= 1e-6) {
        return !ctx.should_stop();
    }
    return common::sleep_interruptible(
        ctx.clock,
        rem_s,
        [&ctx]() { return ctx.should_stop(); },
        kStopPollSliceS);
}

Result<MusicPlayConfig> parse_music_config_object(const JsonValue& root) {
    if (!root.is_object()) {
        return Result<MusicPlayConfig>::failure("music play payload must be a JSON object");
    }

    MusicPlayConfig cfg{};

    // 可选 BPM（默认 120）
    if (const auto* bpm_val = root.find("bpm"); bpm_val != nullptr && !bpm_val->is_null()) {
        const auto bpm_opt = extract_strict_int(*bpm_val);
        if (!bpm_opt.has_value() || *bpm_opt < kMusicMinBpm || *bpm_opt > kMusicMaxBpm) {
            return Result<MusicPlayConfig>::failure("bpm must be an integer in [20, 400]");
        }
        cfg.bpm = *bpm_opt;
    }

    // 乐器（默认 recorder）
    if (const auto* inst_val = root.find("instrument"); inst_val != nullptr && !inst_val->is_null()) {
        if (!inst_val->is_string()) {
            return Result<MusicPlayConfig>::failure("instrument must be a string");
        }
        const auto parsed_inst = parse_music_instrument(inst_val->as_string());
        if (!parsed_inst.has_value()) {
            return Result<MusicPlayConfig>::failure("unsupported instrument");
        }
        cfg.instrument = *parsed_inst;
    }

    // 准备倒计时 lead_in_ms / leadInMs（默认 0）
    const JsonValue* lead_val = root.find("lead_in_ms");
    if (lead_val == nullptr) {
        lead_val = root.find("leadInMs");
    }
    if (lead_val != nullptr && !lead_val->is_null()) {
        const auto lead_opt = extract_strict_int(*lead_val);
        if (!lead_opt.has_value() || *lead_opt < 0 || *lead_opt > kMusicMaxLeadInMs) {
            return Result<MusicPlayConfig>::failure("lead_in_ms must be an integer in [0, 5000]");
        }
        cfg.lead_in_ms = *lead_opt;
    }

    // 最大演奏时长上限（强制不超过 kMusicMaxDurationMs = 300000ms）
    if (const auto* cap_val = root.find("max_duration_ms"); cap_val != nullptr && !cap_val->is_null()) {
        const auto cap_opt = extract_strict_int(*cap_val);
        if (!cap_opt.has_value() || *cap_opt < kMusicMinHoldMs || *cap_opt > kMusicMaxDurationMs) {
            return Result<MusicPlayConfig>::failure("max_duration_ms must be in [38, 300000]");
        }
        cfg.max_duration_ms = *cap_opt;
    }

    // 可选 720p 键位坐标覆盖
    if (const auto* coords_val = root.find("key_coords"); coords_val != nullptr && !coords_val->is_null()) {
        std::string anchor_err;
        if (!parse_custom_key_anchors(*coords_val, cfg.key_anchors_720, anchor_err)) {
            return Result<MusicPlayConfig>::failure(std::move(anchor_err));
        }
        cfg.has_custom_anchors = true;
    }

    // 主协议：keys: [{t_ms, key, hold_ms}]；兼容 PC 协议：events: [{atMs, durationMs, keys: ["A"]}]
    const JsonValue* keys_arr = root.find("keys");
    const bool using_pc_events = (keys_arr == nullptr);
    if (keys_arr == nullptr) {
        keys_arr = root.find("events");
    }
    if (keys_arr == nullptr || !keys_arr->is_array()) {
        return Result<MusicPlayConfig>::failure("keys array is required");
    }
    const auto& items = keys_arr->as_array();
    if (items.empty()) {
        return Result<MusicPlayConfig>::failure("keys array must not be empty");
    }
    if (items.size() > static_cast<std::size_t>(kMusicMaxEvents)) {
        return Result<MusicPlayConfig>::failure("keys count exceeds max limit of 8000");
    }

    cfg.keys.reserve(items.size());
    for (std::size_t i = 0; i < items.size(); ++i) {
        const auto& item = items[i];
        if (!item.is_object()) {
            return Result<MusicPlayConfig>::failure("key event at index " + std::to_string(i) + " must be an object");
        }

        const JsonValue* t_val = using_pc_events ? item.find("atMs") : item.find("t_ms");
        const JsonValue* hold_val = using_pc_events ? item.find("durationMs") : item.find("hold_ms");
        if (t_val == nullptr || hold_val == nullptr) {
            return Result<MusicPlayConfig>::failure("key event at index " + std::to_string(i) +
                                                    " missing timestamp or hold duration");
        }

        const auto t_opt = extract_strict_int(*t_val);
        const auto hold_opt = extract_strict_int(*hold_val);
        if (!t_opt.has_value() || *t_opt < 0 || *t_opt > kMusicMaxDurationMs) {
            return Result<MusicPlayConfig>::failure("t_ms out of range at index " + std::to_string(i));
        }
        if (!hold_opt.has_value() || *hold_opt < kMusicMinHoldMs || *hold_opt > kMusicMaxHoldMs) {
            return Result<MusicPlayConfig>::failure("hold_ms must be in [38, 10000] at index " + std::to_string(i));
        }

        const std::int64_t end_ms =
            static_cast<std::int64_t>(cfg.lead_in_ms) + static_cast<std::int64_t>(*t_opt) +
            static_cast<std::int64_t>(*hold_opt);
        if (end_ms > static_cast<std::int64_t>(cfg.max_duration_ms)) {
            return Result<MusicPlayConfig>::failure("schedule duration exceeds max_duration_ms limit");
        }

        std::optional<char> key_opt;
        if (!using_pc_events) {
            const JsonValue* k_val = item.find("key");
            if (k_val != nullptr) {
                key_opt = extract_key_char(*k_val);
            }
        } else {
            const JsonValue* ev_keys = item.find("keys");
            if (ev_keys == nullptr || !ev_keys->is_array() || ev_keys->as_array().size() != 1u) {
                return Result<MusicPlayConfig>::failure("events[" + std::to_string(i) +
                                                        "].keys must contain exactly 1 key");
            }
            key_opt = extract_key_char(ev_keys->as_array()[0]);
        }

        if (!key_opt.has_value() || !is_music_key_allowed(cfg.instrument, *key_opt)) {
            return Result<MusicPlayConfig>::failure("unsupported note key at index " + std::to_string(i));
        }

        cfg.keys.push_back(MusicKeyEvent{*t_opt, *key_opt, *hold_opt});
    }

    return Result<MusicPlayConfig>::success(std::move(cfg));
}

} // namespace

const char* music_instrument_to_string(MusicInstrument instrument) noexcept {
    switch (instrument) {
    case MusicInstrument::Recorder: return "recorder";
    case MusicInstrument::Guitar: return "guitar";
    case MusicInstrument::Maracas: return "maracas";
    case MusicInstrument::Snare: return "snare";
    }
    return "recorder";
}

std::optional<MusicInstrument> parse_music_instrument(std::string_view text) noexcept {
    const std::string lower = common::to_lower_ascii(common::trim_ascii_view(text));
    if (lower == "recorder") return MusicInstrument::Recorder;
    if (lower == "guitar") return MusicInstrument::Guitar;
    if (lower == "maracas") return MusicInstrument::Maracas;
    if (lower == "snare") return MusicInstrument::Snare;
    return std::nullopt;
}

char normalize_music_key(char raw) noexcept {
    const char up = (raw >= 'a' && raw <= 'z') ? static_cast<char>(raw - 'a' + 'A') : raw;
    switch (up) {
    case 'A':
    case '1': return 'A';
    case 'S':
    case '2': return 'S';
    case 'D':
    case '3': return 'D';
    case 'F':
    case '4': return 'F';
    case 'J':
    case '5': return 'J';
    case 'K':
    case '6': return 'K';
    case 'L':
    case '7': return 'L';
    default: return '\0';
    }
}

int music_key_index(char key) noexcept {
    switch (normalize_music_key(key)) {
    case 'A': return 0;
    case 'S': return 1;
    case 'D': return 2;
    case 'F': return 3;
    case 'J': return 4;
    case 'K': return 5;
    case 'L': return 6;
    default: return -1;
    }
}

bool is_music_key_allowed(MusicInstrument instrument, char key) noexcept {
    const char norm = normalize_music_key(key);
    if (norm == '\0') {
        return false;
    }
    if (instrument == MusicInstrument::Maracas || instrument == MusicInstrument::Snare) {
        return norm == 'F' || norm == 'J';
    }
    return true;
}

Point map_music_key_point(const CoordMapper& mapper,
                          char key,
                          const MusicPlayConfig* cfg) noexcept {
    const int idx = music_key_index(key);
    const auto& table = (cfg != nullptr && cfg->has_custom_anchors)
                            ? cfg->key_anchors_720
                            : kDefaultMusicKeyAnchors720;
    const MusicKeyAnchor720 anchor =
        (idx >= 0 && idx < 7) ? table[static_cast<std::size_t>(idx)] : table[3];

    // 使用 BottomCenter 锚点：在 1280x720 下与原始 x720/y720 像素级一致，
    // 在 20:9 / 21:9 超宽屏与刘海安全区下始终保持 7 音阶琴键居中贴底。
    PointSpec spec{};
    spec.anchor = Anchor::BottomCenter;
    spec.dx = anchor.x720 - 640.0;
    spec.dy = (anchor.y720 - 720.0) * mapper.vertical_scale();
    Point pt = mapper.map_point(spec);

    const int max_x = std::max(0, mapper.frame_width() - 1);
    const int max_y = std::max(0, mapper.frame_height() - 1);
    pt.x = std::clamp(pt.x, 0, max_x);
    pt.y = std::clamp(pt.y, 0, max_y);
    return pt;
}

Result<MusicPlayConfig> MusicPlayConfig::from_json(std::string_view json_text) {
    const std::string_view trimmed = common::trim_ascii_view(json_text);
    if (trimmed.empty()) {
        return Result<MusicPlayConfig>::failure("music play json payload is empty");
    }
    auto parsed = parse_json(trimmed);
    if (!parsed.ok()) {
        return Result<MusicPlayConfig>::failure("invalid music play JSON: " + parsed.error);
    }
    if (!parsed.value.is_object()) {
        return Result<MusicPlayConfig>::failure("music play JSON root must be an object");
    }

    // 支持界面层通过 OptionValue.Inputs(mapOf("plan_json" to ...)) 包装传入的二级 JSON 字符串。
    if (const auto* wrapped = parsed.value.find("plan_json");
        wrapped != nullptr && wrapped->is_string() &&
        parsed.value.find("keys") == nullptr && parsed.value.find("events") == nullptr) {
        auto inner = parse_json(wrapped->as_string());
        if (!inner.ok()) {
            return Result<MusicPlayConfig>::failure("invalid nested plan_json: " + inner.error);
        }
        return parse_music_config_object(inner.value);
    }

    return parse_music_config_object(parsed.value);
}

std::vector<MusicKeyEvent> normalize_music_timeline(const MusicPlayConfig& cfg, int* skipped_out) {
    int skipped = 0;
    const int eff_cap_ms = std::clamp(cfg.max_duration_ms, kMusicMinHoldMs, kMusicMaxDurationMs);
    const int eff_lead_ms = std::clamp(cfg.lead_in_ms, 0, kMusicMaxLeadInMs);

    std::vector<MusicKeyEvent> sorted;
    sorted.reserve(cfg.keys.size());
    for (const auto& ev : cfg.keys) {
        const char norm_key = normalize_music_key(ev.key);
        if (!is_music_key_allowed(cfg.instrument, norm_key) || ev.t_ms < 0) {
            ++skipped;
            continue;
        }
        const int clamped_hold = std::clamp(ev.hold_ms, kMusicMinHoldMs, kMusicMaxHoldMs);
        const std::int64_t abs_start = static_cast<std::int64_t>(eff_lead_ms) + ev.t_ms;
        if (abs_start + kMusicMinHoldMs > eff_cap_ms) {
            ++skipped;
            continue;
        }
        const int max_allowed_hold = static_cast<int>(eff_cap_ms - abs_start);
        sorted.push_back(MusicKeyEvent{ev.t_ms, norm_key, std::min(clamped_hold, max_allowed_hold)});
    }

    std::stable_sort(sorted.begin(), sorted.end(), [](const MusicKeyEvent& a, const MusicKeyEvent& b) {
        if (a.t_ms != b.t_ms) {
            return a.t_ms < b.t_ms;
        }
        return music_key_index(a.key) < music_key_index(b.key);
    });

    const bool monophonic = (cfg.instrument == MusicInstrument::Recorder);
    std::vector<MusicKeyEvent> kept;
    kept.reserve(sorted.size());
    std::array<int, 7> last_idx_by_key{};
    last_idx_by_key.fill(-1);

    // 不提前截断前音：仅当当前音通过碰撞检验被接纳时，才按防重触间隔或单音规则修剪前音尾音。
    for (const auto& ev : sorted) {
        const int key_idx = music_key_index(ev.key);
        if (key_idx < 0) {
            ++skipped;
            continue;
        }

        const int same_pos = last_idx_by_key[static_cast<std::size_t>(key_idx)];
        if (same_pos >= 0) {
            const auto& prev_same = kept[static_cast<std::size_t>(same_pos)];
            if (ev.t_ms - prev_same.t_ms < kMusicMinHoldMs + kMusicMinRetriggerGapMs) {
                ++skipped;
                continue;
            }
        }

        if (monophonic && !kept.empty()) {
            const auto& prev_any = kept.back();
            if (ev.t_ms - prev_any.t_ms < kMusicMinHoldMs) {
                ++skipped;
                continue;
            }
        }

        if (same_pos >= 0) {
            auto& prev_same = kept[static_cast<std::size_t>(same_pos)];
            const int max_prev_hold = ev.t_ms - prev_same.t_ms - kMusicMinRetriggerGapMs;
            prev_same.hold_ms = std::min(prev_same.hold_ms, max_prev_hold);
        }

        if (monophonic && !kept.empty()) {
            auto& prev_any = kept.back();
            const int max_prev_hold = ev.t_ms - prev_any.t_ms;
            prev_any.hold_ms = std::min(prev_any.hold_ms, max_prev_hold);
        }

        last_idx_by_key[static_cast<std::size_t>(key_idx)] = static_cast<int>(kept.size());
        kept.push_back(ev);
    }

    if (skipped_out != nullptr) {
        *skipped_out = skipped;
    }
    return kept;
}

MusicPlayResult run_music_play(TaskContext& ctx, const MusicPlayConfig& cfg) {
    MusicPlayResult result{};
    if (ctx.touch == nullptr || ctx.mapper == nullptr || ctx.clock == nullptr) {
        result.error_code = "invalid_context";
        result.message = "TaskContext missing touch, mapper, or clock";
        ctx.emit_log("[PetitMusicPlay] " + result.message);
        return result;
    }
    if (cfg.keys.empty()) {
        result.error_code = "empty_schedule";
        result.message = "Music timeline has no playable key events";
        ctx.emit_log("[PetitMusicPlay] " + result.message);
        return result;
    }

    int skipped = 0;
    const std::vector<MusicKeyEvent> timeline = normalize_music_timeline(cfg, &skipped);
    result.events_scheduled = static_cast<int>(timeline.size());
    result.events_skipped = skipped;
    if (timeline.empty()) {
        result.error_code = "empty_schedule";
        result.message = "No valid key events remained after timeline normalization";
        ctx.emit_log("[PetitMusicPlay] " + result.message);
        return result;
    }

    const double origin_s = ctx.clock->now_s();
    const double max_deadline_s =
        origin_s + static_cast<double>(std::clamp(cfg.max_duration_ms, kMusicMinHoldMs, kMusicMaxDurationMs)) / 1000.0;
    const double lead_in_s = static_cast<double>(std::clamp(cfg.lead_in_ms, 0, kMusicMaxLeadInMs)) / 1000.0;

    // 任一路径退出都确保抬起所有按下中的触点，杜绝卡键。
    ScopedTouchReleaseGuard release_guard{ctx.touch};
    TouchCommandScope cmd_scope(*ctx.touch, [&ctx]() { return !ctx.should_stop(); });

    ctx.emit_log("[PetitMusicPlay] start instrument=" +
                 std::string(music_instrument_to_string(cfg.instrument)) +
                 " bpm=" + std::to_string(cfg.bpm) +
                 " events=" + std::to_string(timeline.size()) +
                 " lead_in_ms=" + std::to_string(cfg.lead_in_ms));

    auto finalize = [&](bool ok, bool stopped, std::string err_code, std::string msg) {
        ctx.touch->release_all();
        result.ok = ok;
        result.stopped = stopped;
        result.elapsed_s = std::max(0.0, ctx.clock->now_s() - origin_s);
        result.error_code = std::move(err_code);
        result.message = std::move(msg);
        return result;
    };

    if (lead_in_s > 0.0 && !sleep_until_monotonic(ctx, origin_s + lead_in_s)) {
        ctx.emit_log("[PetitMusicPlay] stopped during lead-in");
        return finalize(false, true, "stopped", "Stopped by user during lead-in");
    }

    for (const auto& ev : timeline) {
        if (ctx.should_stop()) {
            ctx.emit_log("[PetitMusicPlay] stopped before event");
            return finalize(false, true, "stopped", "Stopped by user");
        }

        const double event_start_s = origin_s + lead_in_s + static_cast<double>(ev.t_ms) / 1000.0;
        if (event_start_s >= max_deadline_s) {
            ctx.emit_log("[PetitMusicPlay] max duration reached, stopping");
            return finalize(false, false, "max_duration_exceeded", "Max playback duration reached");
        }

        if (!sleep_until_monotonic(ctx, event_start_s)) {
            ctx.emit_log("[PetitMusicPlay] stopped while waiting for beat");
            return finalize(false, true, "stopped", "Stopped by user");
        }

        if (ctx.should_stop()) {
            return finalize(false, true, "stopped", "Stopped by user");
        }

        const double now_s = ctx.clock->now_s();
        if (now_s >= max_deadline_s) {
            return finalize(false, false, "max_duration_exceeded", "Max playback duration reached");
        }

        const double remain_budget_ms = (max_deadline_s - now_s) * 1000.0;
        const int eff_hold_ms =
            std::min(ev.hold_ms, static_cast<int>(std::floor(std::max(0.0, remain_budget_ms))));
        if (eff_hold_ms < kMusicMinHoldMs) {
            return finalize(false, false, "max_duration_exceeded", "Max playback duration reached");
        }

        const Point pt = map_music_key_point(*ctx.mapper, ev.key, &cfg);
        if (eff_hold_ms <= kMusicShortTapThresholdMs) {
            if (!ctx.touch->click_short(pt.x, pt.y, eff_hold_ms, kMusicTouchContact)) {
                const bool stopped = ctx.should_stop();
                return finalize(false,
                                stopped,
                                stopped ? "stopped" : "touch_failed",
                                stopped ? "Stopped by user" : "Touch tap injection failed");
            }
            ++result.taps_sent;
            ++result.events_played;
        } else {
            if (!ctx.touch->down(kMusicTouchContact, pt.x, pt.y)) {
                const bool stopped = ctx.should_stop();
                return finalize(false,
                                stopped,
                                stopped ? "stopped" : "touch_failed",
                                stopped ? "Stopped by user" : "Touch down injection failed");
            }
            const double release_target_s =
                std::min(max_deadline_s, ctx.clock->now_s() + static_cast<double>(eff_hold_ms) / 1000.0);
            const bool held_ok = sleep_until_monotonic(ctx, release_target_s);
            const bool up_ok = ctx.touch->up(kMusicTouchContact);
            if (!held_ok) {
                ctx.emit_log("[PetitMusicPlay] stopped mid-hold, contact released");
                return finalize(false, true, "stopped", "Stopped by user during hold");
            }
            if (!up_ok) {
                return finalize(false, false, "touch_failed", "Touch up injection failed");
            }
            ++result.holds_sent;
            ++result.events_played;
        }
    }

    ctx.emit_log("[PetitMusicPlay] completed played=" + std::to_string(result.events_played) +
                 " skipped=" + std::to_string(result.events_skipped));
    return finalize(true, false, "", "Music playback completed");
}

MusicPlayResult run_music_play_json(TaskContext& ctx, std::string_view json_text) {
    auto parsed = MusicPlayConfig::from_json(json_text);
    if (!parsed.ok()) {
        MusicPlayResult res{};
        res.ok = false;
        res.error_code = "invalid_config";
        res.message = parsed.error;
        ctx.emit_log("[PetitMusicPlay] invalid config: " + parsed.error);
        return res;
    }
    return run_music_play(ctx, parsed.value);
}

} // namespace petit
