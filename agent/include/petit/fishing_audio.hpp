#pragma once

#include <cstddef>
#include <cstdint>
#include <deque>
#include <mutex>
#include <vector>

namespace petit {

// 上游 MaaPetit PR #964 (fishing_audio.py) 碰钩声检测 DSP 常量：
inline constexpr int kKnockSampleRateHz = 48000;
inline constexpr double kKnockHopS = 0.005;                 // 5 ms 步进（240 采样）
inline constexpr double kKnockWindowS = 0.010;              // 10 ms 汉宁窗（480 采样）
inline constexpr double kKnockLookaheadS = 0.080;           // 80 ms 形态前瞻窗
inline constexpr double kKnockPreContextS = 0.030;          // 30 ms 形态前导窗
inline constexpr double kKnockRingSeconds = 0.30;           // 300 ms 环形音频缓冲
inline constexpr double kKnockBandLowHz = 2500.0;           // 碰钩声带通下限
inline constexpr double kKnockBandHighHz = 6000.0;          // 碰钩声带通上限
inline constexpr double kKnockHighFractionMin = 0.30;       // 带内能量占比下限
inline constexpr std::size_t kKnockBaselineFrames = 200;    // 1 秒本底窗口
inline constexpr std::size_t kKnockBaselineMinFrames = 12;  // 最小本底帧数
inline constexpr double kKnockZMin = 8.0;                   // 稳健 MAD Z 分数阈值
inline constexpr double kKnockRefractoryS = 0.28;           // 280 ms 不应期（抑制单次水花/金鱼闪光连发）
inline constexpr double kKnockMinDurationMs = 8.0;          // 峰值后 >0.2*peak 最小持续时长
inline constexpr double kKnockBounceMin = 0.40;             // 峰值后 3..25 ms 二次弹跳比值下限
inline constexpr double kKnockSilenceSeconds = 7.5;         // 连续静默超时提前收竿（防慢游鱼 ~5.5-6.0s 才游近咬钩被误杀，已闻碰钩声仍沿用延长窗口）
inline constexpr double kKnockIgnoreAfterReleaseS = 0.9;    // 抛钩入水飞溅屏蔽期
inline constexpr double kKnockSignalRmsMin = 1e-5;          // 判定音频非静音的最小 RMS
inline constexpr double kKnockSignalGraceS = 1.0;           // 音频流断流宽限期

// 等咬钩阶段音频门控抽象接口（支持生产实时音频采集与离线单测 Mock 注入）。
class IKnockGate {
public:
    virtual ~IKnockGate() = default;

    // 抛钩落水时调用：重置计数并屏蔽入水飞溅期 (released_at_s + 0.9s)。
    virtual void arm(double released_at_s) = 0;

    // 当前音频门控是否可用（采集活跃且有非静音信号）。
    virtual bool available(double now_s) const = 0;

    // 自本次 arm() 屏蔽期结束后累计听到的有效碰钩声次数。
    virtual int knocks() const = 0;

    // 距最近一次有效碰钩声（若尚未听到则距屏蔽期结束）经过的静默秒数。
    virtual double silent_seconds(double now_s) const = 0;
};

// 纯 C++ 实时碰钩声检测器（复刻 MaaPetit PR #964 KnockDetector 算法，零第三方依赖）。
class KnockDetector {
public:
    explicit KnockDetector(int sample_rate_hz = kKnockSampleRateHz);

    void reset();

    // 喂入单声道 float32 PCM（[-1, 1]），返回本批确认的碰钩事件时间戳（单位：流内秒，或相对 now_s）。
    std::vector<double> feed(const float* samples, std::size_t count);

    int sample_rate_hz() const noexcept { return sample_rate_; }
    double stream_time_s() const noexcept { return static_cast<double>(total_samples_) / sample_rate_; }

private:
    struct PendingCandidate {
        std::int64_t centre_sample = 0;
        std::int64_t ready_sample = 0;
    };

    void process_hop(std::int64_t hop_end_sample);
    bool check_shape(std::int64_t centre_sample) const;
    void extract_ring_slice(std::int64_t start_sample, std::size_t length, std::vector<float>& out) const;

    int sample_rate_ = kKnockSampleRateHz;
    std::size_t hop_samples_ = 240;
    std::size_t win_samples_ = 480;
    std::size_t fft_hop_n_ = 512;
    std::size_t lookahead_samples_ = 3840;
    std::size_t pre_samples_ = 1440;
    std::size_t ring_cap_ = 14400;

    std::vector<float> hann_;
    std::vector<float> ring_;
    std::size_t ring_write_ = 0;
    std::int64_t total_samples_ = 0;
    std::int64_t next_hop_end_ = 480;

    std::deque<double> baseline_;
    std::deque<PendingCandidate> pending_;
    double last_knock_stream_s_ = -1e9;
};

// 线程安全实时碰钩声门控（承接 Android AudioRecord / MediaProjection PCM 推送）。
class AudioKnockGate final : public IKnockGate {
public:
    AudioKnockGate() = default;

    void set_stream_active(bool active, double now_s);
    void feed_pcm16(const std::int16_t* samples, std::size_t count, int sample_rate_hz, double now_s);
    void feed_float(const float* samples, std::size_t count, int sample_rate_hz, double now_s);

    void arm(double released_at_s) override;
    bool available(double now_s) const override;
    int knocks() const override;
    double silent_seconds(double now_s) const override;

    bool stream_active() const;
    double last_rms() const;

private:
    void feed_48k_locked(const float* samples, std::size_t count, double now_s);

    mutable std::mutex mu_;
    KnockDetector detector_{kKnockSampleRateHz};
    bool stream_active_ = false;
    double stream_started_s_ = 0.0;
    double last_signal_s_ = -1e9;
    double last_rms_ = 0.0;

    double armed_at_s_ = 0.0;
    double ignore_until_s_ = 0.0;
    double last_knock_s_ = -1e9;
    int knock_count_ = 0;
};

// 进程内全局碰钩声门控单例（Android 侧经 petit_agent_inproc_feed_audio_pcm16 推流）。
AudioKnockGate& global_knock_audio_gate() noexcept;

}  // namespace petit
