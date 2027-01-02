#include <cmath>
#include <iostream>
#include <string>
#include <vector>

#include "petit/common/runtime/clock.hpp"
#include "petit/coord_mapper.hpp"
#include "petit/music_play.hpp"
#include "petit/touch_guard.hpp"

#ifdef PETIT_MUSIC_PLAY_STANDALONE_TEST
namespace petit {
bool TaskContext::should_stop() const {
    if (touch != nullptr && touch->is_stopped()) return true;
    return is_stopping ? is_stopping() : false;
}
void TaskContext::emit_log(std::string_view msg) const {
    if (log) log(msg);
}
} // namespace petit
#endif

namespace {

int g_failed = 0;

void check(bool cond, const char* expr, int line) {
    if (!cond) {
        std::cerr << "[FAIL] line " << line << ": " << expr << "\n";
        ++g_failed;
    }
}

void check_near(double actual, double expected, double tol, const char* expr, int line) {
    if (!std::isfinite(actual) || std::abs(actual - expected) > tol) {
        std::cerr << "[FAIL] line " << line << ": " << expr
                  << " actual=" << actual << " expected=" << expected << " tol=" << tol << "\n";
        ++g_failed;
    }
}

#define EXPECT_TRUE(x) check(static_cast<bool>(x), #x, __LINE__)
#define EXPECT_NEAR(a, e, t) check_near((a), (e), (t), #a " ~= " #e, __LINE__)

class FakeClock final : public petit::IClock {
public:
    explicit FakeClock(double start_s = 10.0) : now_(start_s) {}
    double now_s() const override { return now_; }
    void sleep_s(double seconds) override {
        if (seconds > 0.0) {
            now_ += seconds;
        }
    }
    void set_now_s(double value) { now_ = value; }

private:
    double now_ = 10.0;
};

struct TouchEventLog {
    double t_s = 0.0;
    std::string op;
    int contact = 0;
    int x = 0;
    int y = 0;
    int hold_ms = 0;
};

class RecordingTouchBackend final : public petit::ITouchBackend {
public:
    explicit RecordingTouchBackend(FakeClock& clock) : clock_(clock) {}
    std::vector<TouchEventLog> events;

    bool touch_down(int contact, int x, int y, int) override {
        events.push_back({clock_.now_s(), "down", contact, x, y, 0});
        return true;
    }
    bool touch_move(int contact, int x, int y, int) override {
        events.push_back({clock_.now_s(), "move", contact, x, y, 0});
        return true;
    }
    bool touch_up(int contact) override {
        events.push_back({clock_.now_s(), "up", contact, 0, 0, 0});
        return true;
    }
    bool click(int x, int y, int contact, int) override {
        events.push_back({clock_.now_s(), "click", contact, x, y, 75});
        clock_.sleep_s(0.075);
        return true;
    }
    bool click_short(int x, int y, int hold_ms, int contact, int) override {
        events.push_back({clock_.now_s(), "click_short", contact, x, y, hold_ms});
        clock_.sleep_s(static_cast<double>(hold_ms) / 1000.0);
        return true;
    }
    bool swipe(int x1, int y1, int, int, int duration_ms, int contact, int) override {
        events.push_back({clock_.now_s(), "swipe", contact, x1, y1, duration_ms});
        clock_.sleep_s(static_cast<double>(duration_ms) / 1000.0);
        return true;
    }

private:
    FakeClock& clock_;
};

void test_json_parsing_and_validation() {
    // 1. 标准移动端时间轴载荷
    const std::string valid_json = R"({
        "bpm": 128,
        "instrument": "recorder",
        "lead_in_ms": 200,
        "keys": [
            {"t_ms": 0, "key": "A", "hold_ms": 60},
            {"t_ms": 250, "key": "5", "hold_ms": 180},
            {"t_ms": 500, "key": "l", "hold_ms": 95}
        ]
    })";
    auto parsed = petit::MusicPlayConfig::from_json(valid_json);
    EXPECT_TRUE(parsed.ok());
    EXPECT_TRUE(parsed.value.bpm == 128);
    EXPECT_TRUE(parsed.value.instrument == petit::MusicInstrument::Recorder);
    EXPECT_TRUE(parsed.value.lead_in_ms == 200);
    EXPECT_TRUE(parsed.value.keys.size() == 3u);
    EXPECT_TRUE(parsed.value.keys[0].key == 'A');
    EXPECT_TRUE(parsed.value.keys[1].key == 'J');
    EXPECT_TRUE(parsed.value.keys[2].key == 'L');

    // 2. 支持外层 plan_json 字符串包装
    const std::string wrapped_json =
        R"({"plan_json":"{\"bpm\":100,\"instrument\":\"guitar\",\"keys\":[{\"t_ms\":0,\"key\":\"D\",\"hold_ms\":70}]}"})";
    auto wrapped = petit::MusicPlayConfig::from_json(wrapped_json);
    EXPECT_TRUE(wrapped.ok());
    EXPECT_TRUE(wrapped.value.bpm == 100);
    EXPECT_TRUE(wrapped.value.instrument == petit::MusicInstrument::Guitar);
    EXPECT_TRUE(wrapped.value.keys.size() == 1u && wrapped.value.keys[0].key == 'D');

    // 3. 兼容 PC 载荷 events 格式
    const std::string pc_json =
        R"({"instrument":"snare","leadInMs":100,"events":[{"atMs":0,"durationMs":70,"keys":["F"]},{"atMs":200,"durationMs":70,"keys":["J"]}]})";
    auto pc = petit::MusicPlayConfig::from_json(pc_json);
    EXPECT_TRUE(pc.ok());
    EXPECT_TRUE(pc.value.instrument == petit::MusicInstrument::Snare);
    EXPECT_TRUE(pc.value.lead_in_ms == 100);
    EXPECT_TRUE(pc.value.keys.size() == 2u);

    // 4. 非法输入拒绝用例
    EXPECT_TRUE(!petit::MusicPlayConfig::from_json("").ok());
    EXPECT_TRUE(!petit::MusicPlayConfig::from_json("{bad json").ok());
    EXPECT_TRUE(!petit::MusicPlayConfig::from_json(R"({"bpm":120,"keys":[]})").ok());
    EXPECT_TRUE(!petit::MusicPlayConfig::from_json(R"({"bpm":10,"keys":[{"t_ms":0,"key":"A","hold_ms":60}]})").ok());
    EXPECT_TRUE(!petit::MusicPlayConfig::from_json(R"({"bpm":450,"keys":[{"t_ms":0,"key":"A","hold_ms":60}]})").ok());
    EXPECT_TRUE(!petit::MusicPlayConfig::from_json(R"({"instrument":"piano","keys":[{"t_ms":0,"key":"A","hold_ms":60}]})").ok());
    EXPECT_TRUE(!petit::MusicPlayConfig::from_json(R"({"instrument":"snare","keys":[{"t_ms":0,"key":"A","hold_ms":60}]})").ok());
    EXPECT_TRUE(!petit::MusicPlayConfig::from_json(R"({"keys":[{"t_ms":0,"key":"X","hold_ms":60}]})").ok());
    EXPECT_TRUE(!petit::MusicPlayConfig::from_json(R"({"keys":[{"t_ms":0,"key":"A","hold_ms":20}]})").ok());
    EXPECT_TRUE(!petit::MusicPlayConfig::from_json(R"({"keys":[{"t_ms":0,"key":"A","hold_ms":12000}]})").ok());
    EXPECT_TRUE(!petit::MusicPlayConfig::from_json(R"({"keys":[{"t_ms":-1,"key":"A","hold_ms":60}]})").ok());
    EXPECT_TRUE(!petit::MusicPlayConfig::from_json(R"({"keys":[{"t_ms":299980,"key":"A","hold_ms":100}]})").ok());
}

void test_timeline_normalization_and_monophony() {
    petit::MusicPlayConfig cfg{};
    cfg.instrument = petit::MusicInstrument::Recorder;
    cfg.keys = {
        {200, 'S', 400},
        {0, 'A', 300},   // 重叠到 t=200，单音木笛应截断 hold_ms 到 200
        {20, 'D', 100},  // 距前音仅 20ms < 38ms，跳过且不得缩短 t=0 的前音
        {500, 'S', 200}, // 同键 S 距 t=200 为 300ms，前一个 S(200) 尾音应截断到 300 - 24 = 276ms
        {540, 'S', 100}, // 同键 S 距 t=500 仅 40ms < 38+24=62ms，跳过
    };

    int skipped = 0;
    const auto out = petit::normalize_music_timeline(cfg, &skipped);
    EXPECT_TRUE(skipped == 2);
    EXPECT_TRUE(out.size() == 3u);
    EXPECT_TRUE(out[0].t_ms == 0 && out[0].key == 'A' && out[0].hold_ms == 200);
    EXPECT_TRUE(out[1].t_ms == 200 && out[1].key == 'S' && out[1].hold_ms == 276);
    EXPECT_TRUE(out[2].t_ms == 500 && out[2].key == 'S' && out[2].hold_ms == 200);
}

void test_coordinate_mapping_across_resolutions() {
    // 720p 基准分辨率像素级一致
    petit::CoordMapper m720(1280, 720);
    const auto p_do = petit::map_music_key_point(m720, 'A');
    const auto p_fa = petit::map_music_key_point(m720, 'F');
    const auto p_ti = petit::map_music_key_point(m720, 'L');
    EXPECT_TRUE(p_do.x == 250 && p_do.y == 610);
    EXPECT_TRUE(p_fa.x == 640 && p_fa.y == 610);
    EXPECT_TRUE(p_ti.x == 1030 && p_ti.y == 610);

    // 1080p 16:9 等比放大 1.5x
    petit::CoordMapper m1080(1920, 1080);
    const auto p_do_1080 = petit::map_music_key_point(m1080, 'A');
    const auto p_fa_1080 = petit::map_music_key_point(m1080, 'F');
    EXPECT_TRUE(p_do_1080.x == 375 && p_do_1080.y == 915);
    EXPECT_TRUE(p_fa_1080.x == 960 && p_fa_1080.y == 915);

    // 2400x1080 超宽屏：BottomCenter 保持 F 键水平居中 (x=1200)
    petit::CoordMapper m_wide(2400, 1080);
    const auto p_fa_wide = petit::map_music_key_point(m_wide, 'F');
    EXPECT_TRUE(p_fa_wide.x == 1200 && p_fa_wide.y == 915);

    // 自定义 720p 坐标覆盖
    auto custom = petit::MusicPlayConfig::from_json(
        R"({"keys":[{"t_ms":0,"key":"A","hold_ms":60}],"key_coords":{"A":[300,580]}})");
    EXPECT_TRUE(custom.ok() && custom.value.has_custom_anchors);
    const auto p_custom = petit::map_music_key_point(m720, 'A', &custom.value);
    EXPECT_TRUE(p_custom.x == 300 && p_custom.y == 580);
}

void test_monotonic_playback_tap_and_hold() {
    FakeClock clock(100.0);
    RecordingTouchBackend backend(clock);
    petit::TouchGuard guard(backend, petit::capability_for_backend(petit::BackendMode::Shizuku), &clock);
    petit::CoordMapper mapper(1280, 720);

    petit::TaskContext ctx{};
    ctx.touch = &guard;
    ctx.mapper = &mapper;
    ctx.clock = &clock;

    const std::string payload = R"({
        "bpm": 120,
        "instrument": "recorder",
        "lead_in_ms": 200,
        "keys": [
            {"t_ms": 0,   "key": "A", "hold_ms": 60},
            {"t_ms": 300, "key": "D", "hold_ms": 220},
            {"t_ms": 800, "key": "J", "hold_ms": 70}
        ]
    })";

    const auto res = petit::run_music_play_json(ctx, payload);
    EXPECT_TRUE(res.ok);
    EXPECT_TRUE(!res.stopped);
    EXPECT_TRUE(res.events_scheduled == 3);
    EXPECT_TRUE(res.events_played == 3);
    EXPECT_TRUE(res.taps_sent == 2);
    EXPECT_TRUE(res.holds_sent == 1);
    EXPECT_TRUE(guard.active_count() == 0);

    // 事件序列：click_short(A) -> down(D) -> up(D) -> click_short(J)
    EXPECT_TRUE(backend.events.size() == 4u);
    EXPECT_TRUE(backend.events[0].op == "click_short" && backend.events[0].x == 250 && backend.events[0].hold_ms == 60);
    EXPECT_NEAR(backend.events[0].t_s, 100.200, 0.02);

    EXPECT_TRUE(backend.events[1].op == "down" && backend.events[1].x == 510);
    EXPECT_NEAR(backend.events[1].t_s, 100.500, 0.02);
    EXPECT_TRUE(backend.events[2].op == "up");
    EXPECT_NEAR(backend.events[2].t_s - backend.events[1].t_s, 0.220, 0.02);

    EXPECT_TRUE(backend.events[3].op == "click_short" && backend.events[3].x == 770 && backend.events[3].hold_ms == 70);
    EXPECT_NEAR(backend.events[3].t_s, 101.000, 0.02);
}

void test_cooperative_stop_mid_hold_releases_contact() {
    FakeClock clock(50.0);
    RecordingTouchBackend backend(clock);
    petit::TouchGuard guard(backend, petit::capability_for_backend(petit::BackendMode::Shizuku), &clock);
    petit::CoordMapper mapper(1280, 720);

    petit::TaskContext ctx{};
    ctx.touch = &guard;
    ctx.mapper = &mapper;
    ctx.clock = &clock;
    // 在 50.15s 时触发停止（正处于第一个长按 0..500ms 的中途）
    ctx.is_stopping = [&clock]() { return clock.now_s() >= 50.15; };

    const std::string payload = R"({
        "bpm": 120,
        "instrument": "recorder",
        "keys": [
            {"t_ms": 0,    "key": "A", "hold_ms": 500},
            {"t_ms": 1000, "key": "S", "hold_ms": 200}
        ]
    })";

    const auto res = petit::run_music_play_json(ctx, payload);
    EXPECT_TRUE(!res.ok);
    EXPECT_TRUE(res.stopped);
    EXPECT_TRUE(res.error_code == "stopped");
    EXPECT_TRUE(res.events_played == 0);
    // 关键安全不变量：中断后触点必须完全抬起，绝不卡键
    EXPECT_TRUE(guard.active_count() == 0);
    EXPECT_TRUE(backend.events.size() == 2u);
    EXPECT_TRUE(backend.events[0].op == "down");
    EXPECT_TRUE(backend.events[1].op == "up");
    EXPECT_TRUE(clock.now_s() < 50.25);
}

void test_stop_during_lead_in_sends_zero_touches() {
    FakeClock clock(0.0);
    RecordingTouchBackend backend(clock);
    petit::TouchGuard guard(backend, petit::capability_for_backend(petit::BackendMode::Shizuku), &clock);
    petit::CoordMapper mapper(1280, 720);

    petit::TaskContext ctx{};
    ctx.touch = &guard;
    ctx.mapper = &mapper;
    ctx.clock = &clock;
    ctx.is_stopping = [&clock]() { return clock.now_s() >= 0.05; };

    const std::string payload = R"({
        "bpm": 120,
        "lead_in_ms": 500,
        "keys": [{"t_ms": 0, "key": "A", "hold_ms": 100}]
    })";

    const auto res = petit::run_music_play_json(ctx, payload);
    EXPECT_TRUE(!res.ok && res.stopped);
    EXPECT_TRUE(backend.events.empty());
    EXPECT_TRUE(guard.active_count() == 0);
}

void test_max_duration_cap_runtime_guard() {
    FakeClock clock(200.0);
    RecordingTouchBackend backend(clock);
    petit::TouchGuard guard(backend, petit::capability_for_backend(petit::BackendMode::Shizuku), &clock);
    petit::CoordMapper mapper(1280, 720);

    petit::TaskContext ctx{};
    ctx.touch = &guard;
    ctx.mapper = &mapper;
    ctx.clock = &clock;

    petit::MusicPlayConfig cfg{};
    cfg.max_duration_ms = 250;
    cfg.keys = {
        {0, 'A', 60},
        {300, 'S', 60}, // 超过 max_duration_ms，将被归一化跳过
    };

    const auto res = petit::run_music_play(ctx, cfg);
    EXPECT_TRUE(res.ok);
    EXPECT_TRUE(res.events_played == 1);
    EXPECT_TRUE(res.events_skipped == 1);
    EXPECT_TRUE(guard.active_count() == 0);
}

} // namespace

int main() {
    test_json_parsing_and_validation();
    test_timeline_normalization_and_monophony();
    test_coordinate_mapping_across_resolutions();
    test_monotonic_playback_tap_and_hold();
    test_cooperative_stop_mid_hold_releases_contact();
    test_stop_during_lead_in_sends_zero_touches();
    test_max_duration_cap_runtime_guard();
    if (g_failed == 0) {
        std::cout << "test_music_play: ALL PASSED\n";
        return 0;
    }
    std::cerr << "test_music_play: " << g_failed << " FAILED\n";
    return 1;
}
