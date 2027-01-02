#pragma once

#include <array>
#include <cstdint>
#include <optional>
#include <string>
#include <string_view>
#include <vector>

#include "petit/coord_mapper.hpp"
#include "petit/tasks.hpp"
#include "petit/types.hpp"

namespace petit {

inline constexpr int kMusicMinBpm = 20;
inline constexpr int kMusicMaxBpm = 400;
inline constexpr int kMusicMaxEvents = 8000;
inline constexpr int kMusicMinHoldMs = 38;
inline constexpr int kMusicMaxHoldMs = 10000;
inline constexpr int kMusicMinRetriggerGapMs = 24;
inline constexpr int kMusicMaxLeadInMs = 5000;
inline constexpr int kMusicMaxDurationMs = 300000;
// 短于或等于该阈值的脉冲采用 click_short 点按，高于该阈值采用可中断 down/hold/up 长按。
inline constexpr int kMusicShortTapThresholdMs = 80;

enum class MusicInstrument {
    Recorder,
    Guitar,
    Maracas,
    Snare,
};

struct MusicKeyEvent {
    int t_ms = 0;
    char key = 'A';
    int hold_ms = 45;
};

struct MusicKeyAnchor720 {
    char key = 'A';
    double x720 = 640.0;
    double y720 = 610.0;
};

// 移动端 1280x720 基准下的 7 音阶触控键位（Do..Ti = A S D F J K L，底边居中对称排布）。
inline constexpr std::array<MusicKeyAnchor720, 7> kDefaultMusicKeyAnchors720{{
    MusicKeyAnchor720{'A', 250.0, 610.0},
    MusicKeyAnchor720{'S', 380.0, 610.0},
    MusicKeyAnchor720{'D', 510.0, 610.0},
    MusicKeyAnchor720{'F', 640.0, 610.0},
    MusicKeyAnchor720{'J', 770.0, 610.0},
    MusicKeyAnchor720{'K', 900.0, 610.0},
    MusicKeyAnchor720{'L', 1030.0, 610.0},
}};

struct MusicPlayConfig {
    int bpm = 120;
    MusicInstrument instrument = MusicInstrument::Recorder;
    int lead_in_ms = 0;
    int max_duration_ms = kMusicMaxDurationMs;
    std::vector<MusicKeyEvent> keys;
    std::array<MusicKeyAnchor720, 7> key_anchors_720 = kDefaultMusicKeyAnchors720;
    bool has_custom_anchors = false;

    // 解析 `{bpm, instrument, keys: [{t_ms, key, hold_ms}]}`（亦兼容外层 `{"plan_json": "..."}` 包装与 PC `events` 载荷）。
    [[nodiscard]] static Result<MusicPlayConfig> from_json(std::string_view json_text);
};

struct MusicPlayResult {
    bool ok = false;
    bool stopped = false;
    int events_scheduled = 0;
    int events_played = 0;
    int events_skipped = 0;
    int taps_sent = 0;
    int holds_sent = 0;
    double elapsed_s = 0.0;
    std::string error_code;
    std::string message;
};

[[nodiscard]] const char* music_instrument_to_string(MusicInstrument instrument) noexcept;
[[nodiscard]] std::optional<MusicInstrument> parse_music_instrument(std::string_view text) noexcept;
[[nodiscard]] char normalize_music_key(char raw) noexcept;
[[nodiscard]] int music_key_index(char key) noexcept;
[[nodiscard]] bool is_music_key_allowed(MusicInstrument instrument, char key) noexcept;

// 将 7 音阶键位映射到当前帧坐标（基于 BottomCenter 720p 基准缩放，兼顾 16:9 / 超宽屏与安全区）。
[[nodiscard]] Point map_music_key_point(const CoordMapper& mapper,
                                        char key,
                                        const MusicPlayConfig* cfg = nullptr) noexcept;

// 归一化演奏时间轴：稳定排序、同键防重触截断、木笛单音尾音裁剪与最大时长封顶。
[[nodiscard]] std::vector<MusicKeyEvent> normalize_music_timeline(const MusicPlayConfig& cfg,
                                                                  int* skipped_out = nullptr);

// 执行移动端自动乐器触控时间轴演奏（单调时钟精准调度 + 全程响应 should_stop + RAII 触点释放）。
[[nodiscard]] MusicPlayResult run_music_play(TaskContext& ctx, const MusicPlayConfig& cfg);

// 直接从 JSON 载荷解析并执行自动演奏，供 MaaAgent Action 入口调用。
[[nodiscard]] MusicPlayResult run_music_play_json(TaskContext& ctx, std::string_view json_text);

} // namespace petit
