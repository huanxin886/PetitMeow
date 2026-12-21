#include "petit/footprints_scheduler.hpp"

#include <algorithm>
#include <cctype>
#include <cmath>
#include <cstdio>
#include <ctime>

namespace petit {

namespace {

std::string normalize_ascii_token(std::string_view raw) {
    std::string out;
    out.reserve(raw.size());
    for (unsigned char ch : raw) {
        if (std::isspace(ch)) continue;
        if (ch == '-') {
            out.push_back('_');
        } else {
            out.push_back(static_cast<char>(std::tolower(ch)));
        }
    }
    return out;
}

bool is_leap_year(int y) noexcept {
    return (y % 4 == 0 && y % 100 != 0) || (y % 400 == 0);
}

int days_in_month(int y, int m) noexcept {
    static constexpr int kDays[12] = {31, 28, 31, 30, 31, 30, 31, 31, 30, 31, 30, 31};
    if (m < 1 || m > 12) return 30;
    if (m == 2 && is_leap_year(y)) return 29;
    return kDays[m - 1];
}

void decrement_one_calendar_day(int& y, int& m, int& d) noexcept {
    if (d > 1) {
        --d;
        return;
    }
    if (m > 1) {
        --m;
        d = days_in_month(y, m);
        return;
    }
    --y;
    m = 12;
    d = 31;
}

std::string trim_ascii(std::string_view raw) {
    std::size_t a = 0;
    std::size_t b = raw.size();
    while (a < b && std::isspace(static_cast<unsigned char>(raw[a]))) ++a;
    while (b > a && std::isspace(static_cast<unsigned char>(raw[b - 1]))) --b;
    return std::string(raw.substr(a, b - a));
}

int parse_int_or(const JsonValue* v, int fallback) {
    if (!v) return fallback;
    if (v->is_number()) {
        const double d = v->as_double(static_cast<double>(fallback));
        if (!std::isfinite(d)) return fallback;
        return static_cast<int>(std::lround(d));
    }
    if (v->is_string() && !v->as_string().empty()) {
        try {
            return std::stoi(trim_ascii(v->as_string()));
        } catch (...) {
            return fallback;
        }
    }
    return fallback;
}

int normalize_periodic_interval_minutes(int raw) noexcept {
    return (raw == 30) ? 30 : 60;
}

int parse_periodic_interval_value(const JsonValue* v, int fallback) {
    if (!v) return normalize_periodic_interval_minutes(fallback);
    if (v->is_number()) {
        return normalize_periodic_interval_minutes(parse_int_or(v, fallback));
    }
    if (v->is_string() && !v->as_string().empty()) {
        const std::string tok = normalize_ascii_token(v->as_string());
        if (tok == "half_hourly" || tok == "halfhourly" || tok == "30" || tok == "30m" || tok == "30min") {
            return 30;
        }
        if (tok == "hourly" || tok == "60" || tok == "60m" || tok == "60min") {
            return 60;
        }
        return normalize_periodic_interval_minutes(parse_int_or(v, fallback));
    }
    return normalize_periodic_interval_minutes(fallback);
}

// Howard Hinnant's exact civil-date-to-days algorithm (days since 1970-01-01).
std::int64_t days_from_civil(int y, int m, int d) noexcept {
    const std::int64_t yr = static_cast<std::int64_t>(y) - (m <= 2 ? 1 : 0);
    const std::int64_t era = (yr >= 0 ? yr : yr - 399) / 400;
    const std::int64_t yoe = yr - era * 400;
    const std::int64_t doy = (153 * (m + (m > 2 ? -3 : 9)) + 2) / 5 + d - 1;
    const std::int64_t doe = yoe * 365 + yoe / 4 - yoe / 100 + doy;
    return era * 146097 + doe - 719468;
}

} // namespace

WallLocalTime WallLocalTime::now_local() {
    WallLocalTime out{};
    const std::time_t t = std::time(nullptr);
    std::tm tm_buf{};
#if defined(_WIN32)
    localtime_s(&tm_buf, &t);
#else
    localtime_r(&t, &tm_buf);
#endif
    out.year = tm_buf.tm_year + 1900;
    out.month = tm_buf.tm_mon + 1;
    out.day = tm_buf.tm_mday;
    out.hour = tm_buf.tm_hour;
    out.minute = tm_buf.tm_min;
    out.second = tm_buf.tm_sec;
    return out;
}

bool parse_footprints_hhmm(std::string_view raw, int& out_hour, int& out_minute) {
    // 兼容中文全角冒号「：」（UTF-8: EF BC 9A），防止用户输入 05：50 被误拒。
    std::string cleaned;
    cleaned.reserve(raw.size());
    for (std::size_t i = 0; i < raw.size(); ++i) {
        const unsigned char c = static_cast<unsigned char>(raw[i]);
        if (std::isspace(c)) continue;
        if (i + 2 < raw.size() &&
            c == 0xEF &&
            static_cast<unsigned char>(raw[i + 1]) == 0xBC &&
            static_cast<unsigned char>(raw[i + 2]) == 0x9A) {
            cleaned.push_back(':');
            i += 2;
            continue;
        }
        cleaned.push_back(static_cast<char>(c));
    }
    if (cleaned.empty()) {
        out_hour = 5;
        out_minute = 50;
        return true;
    }
    const std::size_t colon = cleaned.find(':');
    if (colon == std::string::npos || colon == 0 || colon + 1 >= cleaned.size() ||
        cleaned.find(':', colon + 1) != std::string::npos) {
        return false;
    }
    const std::string hs = cleaned.substr(0, colon);
    const std::string ms = cleaned.substr(colon + 1);
    if (hs.size() > 2 || ms.size() != 2) return false;
    for (char c : hs) {
        if (!std::isdigit(static_cast<unsigned char>(c))) return false;
    }
    for (char c : ms) {
        if (!std::isdigit(static_cast<unsigned char>(c))) return false;
    }
    const int h = std::stoi(hs);
    const int m = std::stoi(ms);
    if (h < 0 || h > 23 || m < 0 || m > 59) return false;
    out_hour = h;
    out_minute = m;
    return true;
}

std::string format_footprints_hhmm(int hour, int minute) {
    const int h = std::clamp(hour, 0, 23);
    const int m = std::clamp(minute, 0, 59);
    char buf[16];
    std::snprintf(buf, sizeof(buf), "%02d:%02d", h, m);
    return std::string(buf);
}

std::string_view footprints_trigger_mode_name(FootprintsTriggerMode mode) noexcept {
    switch (mode) {
    case FootprintsTriggerMode::Interval: return "interval";
    case FootprintsTriggerMode::Scheduled: return "scheduled";
    case FootprintsTriggerMode::Hybrid: return "hybrid";
    case FootprintsTriggerMode::Realtime: return "realtime";
    case FootprintsTriggerMode::Periodic: return "periodic";
    }
    return "interval";
}

std::string_view footprints_idle_policy_name(FootprintsIdlePolicy policy) noexcept {
    switch (policy) {
    case FootprintsIdlePolicy::AfterCatchOrGap: return "after_catch_or_gap";
    case FootprintsIdlePolicy::PatrolGapOnly: return "patrol_gap_only";
    }
    return "after_catch_or_gap";
}

std::string_view footprints_scope_name(FootprintsScope scope) noexcept {
    switch (scope) {
    case FootprintsScope::DailyOnly: return "daily_only";
    case FootprintsScope::All: return "all";
    }
    return "daily_only";
}

bool try_parse_footprints_trigger_mode(std::string_view raw, FootprintsTriggerMode& out) noexcept {
    const std::string tok = normalize_ascii_token(raw);
    if (tok == "interval") {
        out = FootprintsTriggerMode::Interval;
        return true;
    }
    if (tok == "scheduled") {
        out = FootprintsTriggerMode::Scheduled;
        return true;
    }
    if (tok == "hybrid") {
        out = FootprintsTriggerMode::Hybrid;
        return true;
    }
    if (tok == "realtime" || tok == "immediate") {
        out = FootprintsTriggerMode::Realtime;
        return true;
    }
    if (tok == "periodic" || tok == "hourly" || tok == "half_hourly") {
        out = FootprintsTriggerMode::Periodic;
        return true;
    }
    return false;
}

bool try_parse_footprints_idle_policy(std::string_view raw, FootprintsIdlePolicy& out) noexcept {
    const std::string tok = normalize_ascii_token(raw);
    if (tok == "after_catch_or_gap") {
        out = FootprintsIdlePolicy::AfterCatchOrGap;
        return true;
    }
    if (tok == "patrol_gap_only") {
        out = FootprintsIdlePolicy::PatrolGapOnly;
        return true;
    }
    return false;
}

bool try_parse_footprints_scope(std::string_view raw, FootprintsScope& out) noexcept {
    const std::string tok = normalize_ascii_token(raw);
    if (tok == "daily_only" || tok == "daily") {
        out = FootprintsScope::DailyOnly;
        return true;
    }
    if (tok == "all" || tok == "both") {
        out = FootprintsScope::All;
        return true;
    }
    return false;
}

void parse_footprints_schedule_json(const JsonValue& obj, FootprintsScheduleConfig& out) {
    if (!obj.is_object()) return;

    auto apply_timing_fields = [&](std::string_view mode_key,
                                   std::string_view interval_key,
                                   std::string_view periodic_interval_key,
                                   std::string_view time_key) {
        const JsonValue* mode_v = obj.find(mode_key);
        if (mode_v && mode_v->is_string() && !mode_v->as_string().empty()) {
            FootprintsTriggerMode parsed = out.trigger_mode;
            if (try_parse_footprints_trigger_mode(mode_v->as_string(), parsed)) {
                out.trigger_mode = parsed;
                const std::string tok = normalize_ascii_token(mode_v->as_string());
                if (tok == "half_hourly") {
                    out.periodic_interval_minutes = 30;
                } else if (tok == "hourly") {
                    out.periodic_interval_minutes = 60;
                }
            }
        }

        if (const JsonValue* iv = obj.find(interval_key); iv != nullptr) {
            const int mins = parse_int_or(iv, out.interval_minutes);
            out.interval_minutes = std::clamp(mins, 5, 360);
        }

        if (const JsonValue* piv = obj.find(periodic_interval_key); piv != nullptr) {
            out.periodic_interval_minutes = parse_periodic_interval_value(piv, out.periodic_interval_minutes);
        }

        const JsonValue* time_v = obj.find(time_key);
        if (time_v != nullptr) {
            if (time_v->is_string()) {
                const std::string raw = trim_ascii(time_v->as_string());
                if (raw.empty()) {
                    out.schedule_time = "05:50";
                    out.schedule_hour = 5;
                    out.schedule_minute = 50;
                    out.schedule_time_valid = true;
                } else {
                    int h = 5;
                    int m = 50;
                    if (parse_footprints_hhmm(raw, h, m)) {
                        out.schedule_hour = h;
                        out.schedule_minute = m;
                        out.schedule_time = format_footprints_hhmm(h, m);
                        out.schedule_time_valid = true;
                    } else {
                        out.schedule_time = raw;
                        out.schedule_hour = 5;
                        out.schedule_minute = 50;
                        out.schedule_time_valid = false;
                    }
                }
            } else {
                out.schedule_time = "05:50";
                out.schedule_hour = 5;
                out.schedule_minute = 50;
                out.schedule_time_valid = false;
            }
        }
    };

    if (const JsonValue* unified_v = obj.find("footprints_use_unified_time");
        unified_v && unified_v->is_bool()) {
        out.use_unified_time = unified_v->as_bool();
    }

    // 开启「使用统一时间领取」时仅读取全局共享的 unified_footprints_* 键组，
    // 彻底与单任务 footprints_* 隔离，避免缺省键时串入残留局部配置。
    if (out.use_unified_time) {
        apply_timing_fields("unified_footprints_trigger_mode",
                            "unified_footprints_interval_min",
                            "unified_footprints_periodic_interval_min",
                            "unified_footprints_schedule_time");
    } else {
        apply_timing_fields("footprints_trigger_mode",
                            "footprints_interval_min",
                            "footprints_periodic_interval_min",
                            "footprints_schedule_time");
        // 兼容上游 #1202 键名（仅当原生键未显式指定时生效）。
        if (obj.find("footprints_trigger_mode") == nullptr) {
            if (const JsonValue* up_mode = obj.find("auto_claim_footprints_mode");
                up_mode && up_mode->is_string() && !up_mode->as_string().empty()) {
                FootprintsTriggerMode parsed = out.trigger_mode;
                if (try_parse_footprints_trigger_mode(up_mode->as_string(), parsed)) {
                    out.trigger_mode = parsed;
                }
            }
        }
        if (obj.find("footprints_periodic_interval_min") == nullptr) {
            if (const JsonValue* up_iv = obj.find("auto_claim_footprints_interval_minutes"); up_iv != nullptr) {
                out.periodic_interval_minutes = parse_periodic_interval_value(up_iv, out.periodic_interval_minutes);
            }
        }
    }

    if (const JsonValue* pol_v = obj.find("footprints_idle_policy"); pol_v && pol_v->is_string()) {
        FootprintsIdlePolicy parsed = out.idle_policy;
        if (try_parse_footprints_idle_policy(pol_v->as_string(), parsed)) {
            out.idle_policy = parsed;
        }
    }

    if (const JsonValue* sc_v = obj.find("footprints_scope"); sc_v && sc_v->is_string()) {
        FootprintsScope parsed = out.scope;
        if (try_parse_footprints_scope(sc_v->as_string(), parsed)) {
            out.scope = parsed;
        }
    }
}

void parse_footprints_schedule_json(std::string_view json_text, FootprintsScheduleConfig& out) {
    if (json_text.empty()) return;
    auto parsed = parse_json(json_text);
    if (!parsed.ok() || !parsed.value.is_object()) return;
    parse_footprints_schedule_json(parsed.value, out);
}

std::string compute_game_day_key(const WallLocalTime& local, int daily_reset_hour) {
    int y = std::clamp(local.year, 1970, 9999);
    int m = std::clamp(local.month, 1, 12);
    int d = std::clamp(local.day, 1, days_in_month(y, m));
    const int reset_h = std::clamp(daily_reset_hour, 0, 23);
    if (local.hour < reset_h) {
        decrement_one_calendar_day(y, m, d);
    }
    char buf[32];
    std::snprintf(buf, sizeof(buf), "%04d-%02d-%02d", y, m, d);
    return std::string(buf);
}

int minutes_since_game_day_reset(int hour, int minute, int daily_reset_hour) noexcept {
    const int h = std::clamp(hour, 0, 23);
    const int m = std::clamp(minute, 0, 59);
    const int r = std::clamp(daily_reset_hour, 0, 23);
    const int delta_h = (h - r + 24) % 24;
    return delta_h * 60 + m;
}

std::int64_t compute_periodic_slot_index(const WallLocalTime& local, int period_minutes) noexcept {
    const int period = normalize_periodic_interval_minutes(period_minutes);
    const int y = std::clamp(local.year, 1970, 9999);
    const int m = std::clamp(local.month, 1, 12);
    const int d = std::clamp(local.day, 1, days_in_month(y, m));
    const int h = std::clamp(local.hour, 0, 23);
    const int min = std::clamp(local.minute, 0, 59);
    const std::int64_t slots_per_day = 1440 / period;
    const std::int64_t day_idx = days_from_civil(y, m, d);
    return day_idx * slots_per_day + (h * 60 + min) / period;
}

FootprintsScheduler::FootprintsScheduler(const FootprintsScheduleConfig& cfg) {
    configure(cfg);
}

void FootprintsScheduler::configure(const FootprintsScheduleConfig& cfg) {
    cfg_ = cfg;
    cfg_.interval_minutes = std::clamp(cfg_.interval_minutes, 5, 360);
    cfg_.periodic_interval_minutes = normalize_periodic_interval_minutes(cfg_.periodic_interval_minutes);
    cfg_.daily_reset_hour = std::clamp(cfg_.daily_reset_hour, 0, 23);
    cfg_.scheduled_max_retries = std::clamp(cfg_.scheduled_max_retries, 1, 10);
    if (!cfg_.schedule_time.empty()) {
        int h = 5;
        int m = 50;
        if (parse_footprints_hhmm(cfg_.schedule_time, h, m)) {
            cfg_.schedule_hour = h;
            cfg_.schedule_minute = m;
            cfg_.schedule_time = format_footprints_hhmm(h, m);
            cfg_.schedule_time_valid = true;
        } else {
            cfg_.schedule_hour = 5;
            cfg_.schedule_minute = 50;
            cfg_.schedule_time_valid = false;
        }
    } else {
        cfg_.schedule_hour = 5;
        cfg_.schedule_minute = 50;
        cfg_.schedule_time = "05:50";
        cfg_.schedule_time_valid = true;
    }
}

void FootprintsScheduler::start_session(double mono_now_s) {
    session_started_ = true;
    // 间隔模式从开局后满一个间隔窗口再顺便检查，避免刚开竿就打断第一轮钓鱼节奏。
    next_interval_due_s_ = mono_now_s + static_cast<double>(cfg_.interval_minutes) * 60.0;
    interval_no_badge_retry_until_s_ = -1e9;
    realtime_cooldown_until_s_ = -1e9;
    periodic_anchor_initialized_ = false;
    periodic_last_handled_slot_ = -1;
    periodic_retry_until_s_ = -1e9;
}

bool FootprintsScheduler::consume_invalid_time_warning() {
    if (!cfg_.uses_schedule() || cfg_.schedule_time_valid || invalid_time_warned_) {
        return false;
    }
    invalid_time_warned_ = true;
    return true;
}

bool FootprintsScheduler::allows_boundary(FootprintsBoundaryKind boundary) const noexcept {
    if (cfg_.idle_policy == FootprintsIdlePolicy::PatrolGapOnly) {
        return boundary == FootprintsBoundaryKind::PatrolGap;
    }
    return true;
}

void FootprintsScheduler::sync_game_day(const WallLocalTime& local) {
    const std::string day_key = compute_game_day_key(local, cfg_.daily_reset_hour);
    if (active_game_day_ != day_key) {
        active_game_day_ = day_key;
        scheduled_done_today_ = false;
        scheduled_failures_ = 0;
        scheduled_retry_until_s_ = -1e9;
    }
}

bool FootprintsScheduler::is_scheduled_due_now(const WallLocalTime& local) const noexcept {
    const int cur_min = minutes_since_game_day_reset(local.hour, local.minute, cfg_.daily_reset_hour);
    const int target_min = minutes_since_game_day_reset(cfg_.schedule_hour, cfg_.schedule_minute, cfg_.daily_reset_hour);
    return cur_min >= target_min;
}

bool FootprintsScheduler::is_periodic_prereset_due_now(const WallLocalTime& local) const noexcept {
    // 每日游戏日重置前 10 分钟窗口（默认 06:00 重置 -> 05:50..05:59）。
    const int cur_min = minutes_since_game_day_reset(local.hour, local.minute, cfg_.daily_reset_hour);
    return cur_min >= (24 * 60 - 10);
}

FootprintsDecision FootprintsScheduler::evaluate(double mono_now_s,
                                                 const WallLocalTime& local,
                                                 FootprintsBoundaryKind boundary) {
    FootprintsDecision out{};
    out.daily_only = cfg_.daily_only();

    if (!session_started_) {
        start_session(mono_now_s);
    }
    if (!allows_boundary(boundary)) {
        out.reason = "boundary_blocked";
        return out;
    }

    sync_game_day(local);

    auto eval_scheduled_branch = [&]() -> FootprintsDecision {
        FootprintsDecision sd{};
        sd.daily_only = cfg_.daily_only();
        if (!is_scheduled_due_now(local)) {
            sd.reason = "not_due";
            return sd;
        }
        if (scheduled_done_today_) {
            sd.reason = "already_claimed_today";
            return sd;
        }
        if (scheduled_failures_ >= cfg_.scheduled_max_retries) {
            sd.reason = "retry_exhausted";
            return sd;
        }
        if (mono_now_s < scheduled_retry_until_s_) {
            sd.reason = "retry_cooldown";
            return sd;
        }
        sd.should_check = true;
        sd.force_open_without_badge = true;
        sd.is_scheduled_run = true;
        sd.reason = "scheduled_due";
        return sd;
    };

    auto eval_interval_branch = [&]() -> FootprintsDecision {
        FootprintsDecision id{};
        id.daily_only = cfg_.daily_only();
        if (mono_now_s < next_interval_due_s_) {
            id.reason = "interval_wait";
            return id;
        }
        if (mono_now_s < interval_no_badge_retry_until_s_) {
            id.reason = "no_badge_throttle";
            return id;
        }
        id.should_check = true;
        id.force_open_without_badge = false;
        id.is_scheduled_run = false;
        id.reason = "interval_due";
        return id;
    };

    switch (cfg_.trigger_mode) {
    case FootprintsTriggerMode::Scheduled:
        return eval_scheduled_branch();

    case FootprintsTriggerMode::Interval:
        return eval_interval_branch();

    case FootprintsTriggerMode::Hybrid: {
        // 混合模式：到达每日刷新前定点窗口且当日尚未兜底完成时，优先执行定点兜底；其余时段按间隔顺便领取。
        const FootprintsDecision sd = eval_scheduled_branch();
        if (sd.should_check) {
            return sd;
        }
        return eval_interval_branch();
    }

    case FootprintsTriggerMode::Realtime:
        if (mono_now_s < realtime_cooldown_until_s_) {
            out.reason = "cooldown";
            return out;
        }
        out.should_check = true;
        out.force_open_without_badge = false;
        out.is_scheduled_run = false;
        out.reason = "realtime_ready";
        return out;

    case FootprintsTriggerMode::Periodic: {
        // 1) 每日 06:00 重置前 05:50 兜底补领（每游戏日最多成功一次，跨 06:00 自动重置）。
        if (is_periodic_prereset_due_now(local) && !scheduled_done_today_) {
            if (scheduled_failures_ < cfg_.scheduled_max_retries && mono_now_s >= scheduled_retry_until_s_) {
                out.should_check = true;
                out.force_open_without_badge = true;
                out.is_scheduled_run = true;
                out.reason = "periodic_prereset_catchup";
                return out;
            }
        }
        // 2) 自然时钟整点 / 每半小时槽位：启动后等待下一个自然边界，跳过多档时自动合并为一次检查。
        const std::int64_t cur_slot = compute_periodic_slot_index(local, cfg_.periodic_interval_minutes);
        if (!periodic_anchor_initialized_) {
            periodic_anchor_initialized_ = true;
            periodic_last_handled_slot_ = cur_slot;
            out.reason = "periodic_wait_next_boundary";
            return out;
        }
        if (cur_slot <= periodic_last_handled_slot_) {
            out.reason = "periodic_wait";
            return out;
        }
        if (mono_now_s < periodic_retry_until_s_) {
            out.reason = "periodic_retry_cooldown";
            return out;
        }
        out.should_check = true;
        out.force_open_without_badge = false;
        out.is_scheduled_run = false;
        out.reason = "periodic_due";
        return out;
    }
    }

    out.reason = "disabled";
    return out;
}

void FootprintsScheduler::record_attempt_result(const FootprintsAttemptOutcome& outcome,
                                                double mono_now_s,
                                                const WallLocalTime& local) {
    sync_game_day(local);

    if (!outcome.triggered) {
        if (cfg_.uses_periodic() && !outcome.is_scheduled_run) {
            // 定时周期到点但右上角无礼盒角标：直接记为本档已检，不打开手册且不重复骚扰直至下一自然边界。
            periodic_anchor_initialized_ = true;
            periodic_last_handled_slot_ = compute_periodic_slot_index(local, cfg_.periodic_interval_minutes);
            periodic_retry_until_s_ = -1e9;
            return;
        }
        // 仅做零 OCR 角标预检未见角标：不计入打开失败，间隔模式下短节流 20s 避免每帧重复扫描。
        if (cfg_.uses_interval() && !outcome.is_scheduled_run) {
            interval_no_badge_retry_until_s_ = mono_now_s + 20.0;
        }
        return;
    }

    ++total_attempts_;
    if (outcome.claimed_count > 0) {
        total_claimed_ += outcome.claimed_count;
    }

    // 核心安全降级铁律：只有确认成功打开手册、确认完整退出回到主世界 HUD 且无未核验点击失败，
    // 才允许推进定时完成态或正常间隔周期；任何异常绝不误标「本日已完成」。
    const bool clean_complete = outcome.opened && outcome.returned_to_hud && !outcome.claim_unverified;

    if (outcome.is_scheduled_run) {
        if (clean_complete) {
            scheduled_done_today_ = true;
            scheduled_failures_ = 0;
            scheduled_retry_until_s_ = -1e9;
            if (cfg_.uses_interval()) {
                next_interval_due_s_ = mono_now_s + static_cast<double>(cfg_.interval_minutes) * 60.0;
                interval_no_badge_retry_until_s_ = -1e9;
            }
            if (cfg_.uses_periodic()) {
                periodic_anchor_initialized_ = true;
                periodic_last_handled_slot_ = compute_periodic_slot_index(local, cfg_.periodic_interval_minutes);
                periodic_retry_until_s_ = -1e9;
            }
        } else {
            ++scheduled_failures_;
            scheduled_retry_until_s_ = mono_now_s + std::max(10.0, cfg_.scheduled_retry_cooldown_s);
        }
        return;
    }

    if (cfg_.uses_periodic()) {
        if (clean_complete) {
            periodic_anchor_initialized_ = true;
            periodic_last_handled_slot_ = compute_periodic_slot_index(local, cfg_.periodic_interval_minutes);
            periodic_retry_until_s_ = -1e9;
        } else {
            periodic_retry_until_s_ = mono_now_s + std::max(10.0, cfg_.fail_cooldown_s);
        }
        return;
    }

    if (cfg_.trigger_mode == FootprintsTriggerMode::Realtime) {
        if (!clean_complete) {
            realtime_cooldown_until_s_ = mono_now_s + std::max(10.0, cfg_.fail_cooldown_s);
        } else if (outcome.claimed_count > 0) {
            realtime_cooldown_until_s_ = mono_now_s + std::max(5.0, cfg_.realtime_cooldown_s);
        } else {
            realtime_cooldown_until_s_ = mono_now_s + std::max(10.0, cfg_.zero_claim_cooldown_s);
        }
        return;
    }

    // Interval / Hybrid（非定点分支）
    if (clean_complete) {
        next_interval_due_s_ = mono_now_s + static_cast<double>(cfg_.interval_minutes) * 60.0;
        interval_no_badge_retry_until_s_ = -1e9;
    } else {
        // 打开/核验/退出失败时按较短退避冷却重试，不推迟一整个长间隔也不死循环轰炸。
        next_interval_due_s_ = mono_now_s + std::max(10.0, cfg_.fail_cooldown_s);
        interval_no_badge_retry_until_s_ = -1e9;
    }
}

std::string FootprintsScheduler::describe_policy_cn() const {
    const std::string prefix = cfg_.use_unified_time ? "[统一]" : "";
    const std::string scope_cn = cfg_.daily_only() ? "仅每日" : "常驻+每日";
    const std::string idle_cn =
        (cfg_.idle_policy == FootprintsIdlePolicy::PatrolGapOnly) ? "仅巡逻空隙" : "收竿/空隙";
    const std::string time_str = format_footprints_hhmm(cfg_.schedule_hour, cfg_.schedule_minute);
    switch (cfg_.trigger_mode) {
    case FootprintsTriggerMode::Interval:
        return prefix + "每" + std::to_string(cfg_.interval_minutes) + "分钟(" + idle_cn + "/" + scope_cn + ")";
    case FootprintsTriggerMode::Scheduled:
        return prefix + "每日" + time_str + "定点(" + idle_cn + "/" + scope_cn + ")";
    case FootprintsTriggerMode::Hybrid:
        return prefix + "每" + std::to_string(cfg_.interval_minutes) + "分钟+" + time_str + "兜底(" + idle_cn + "/" +
               scope_cn + ")";
    case FootprintsTriggerMode::Realtime:
        return prefix + "实时角标(" + idle_cn + "/" + scope_cn + ")";
    case FootprintsTriggerMode::Periodic: {
        const std::string period_cn =
            (cfg_.periodic_interval_minutes == 30) ? "每半小时周期(+05:50补领)" : "每小时整点周期(+05:50补领)";
        return prefix + period_cn + "(" + idle_cn + "/" + scope_cn + ")";
    }
    }
    return prefix + scope_cn;
}

} // namespace petit
