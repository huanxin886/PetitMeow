#pragma once

#include "../task_internal.hpp"

namespace petit {
class RhythmAudioRuntime;
struct RhythmChartLibrary;
struct SongCard;
} // namespace petit

namespace petit::detail {

// 节拍演奏单场会话结束原因：严格区分正常完成、未进入、手动停止与截屏失败，避免中途停止误计为整曲完成。
enum class RhythmSessionEnd {
    NotEntered,
    Completed,
    Stopped,
    CaptureFailed,
};

RhythmSessionEnd run_single_rhythm_session(TaskContext& ctx,
                                           double replay_bias_s,
                                           int& bars_replayed,
                                           int& notes_played,
                                           Image* out_last_frame = nullptr,
                                           RhythmAudioRuntime* audio_rt = nullptr,
                                           const SongCard* song_card = nullptr,
                                           double audio_replay_bias_s = -0.130,
                                           const RhythmChartLibrary* charts = nullptr,
                                           double capture_lag_s = RhythmDetector::kVisionCaptureLagS);

} // namespace petit::detail
