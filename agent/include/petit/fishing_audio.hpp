#pragma once

#include <atomic>
#include <complex>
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
inline constexpr double kKnockMaxDurationMs = 26.0;         // 峰值后 >0.2*peak 最大持续时长（过滤 40-70ms 宽带大水花/瀑布/长环境音）
inline constexpr double kKnockAbsPeakMin = 0.010;           // 2.5-6kHz 带通包络峰值绝对底噪门限（防静音段微小杂音被 MAD 放大）
inline constexpr double kKnockBounceMin = 0.40;             // 峰值后 3..25 ms 二次弹跳比值下限
inline constexpr double kKnockValleyMax = 0.55;             // 主峰与二次弹跳之间必须先回落形成波谷（<= 0.55*peak，过滤平坦持续音）
inline constexpr double kKnockSpectralCrestMin = 6.5;       // 2.5-6kHz 谱峰因子下限（max/mean >= 6.5，过滤宽带平坦瀑布/水花噪声）
inline constexpr double kKnockHi2OverKnockMax = 0.50;       // 6-12kHz / 2.5-6kHz 振幅比上限（过滤高频嘶嘶声与环境水滴）
inline constexpr double kKnockSilenceSeconds = 7.5;         // 连续静默超时提前收竿（防慢游鱼 ~5.5-6.0s 才游近咬钩被误杀，已闻碰钩声仍沿用延长窗口）
inline constexpr double kKnockIgnoreAfterReleaseS = 0.9;    // 抛钩入水飞溅屏蔽期
inline constexpr double kKnockSignalRmsMin = 1e-5;          // 判定音频流收到非零块的最小 RMS（流存活信号）
inline constexpr double kKnockSignalGraceS = 1.0;           // 音频流断流宽限期
inline constexpr double kKnockEffectiveRmsMin = 5e-4;       // 判定达到有效游戏音频电平的块 RMS 门限（-66 dBFS，高于 PCM16 1-LSB 约 24 dB）
inline constexpr double kKnockEffectivePeakMin = 3e-3;      // 判定达到有效游戏音频电平的块峰值门限（-50.5 dBFS）
inline constexpr double kKnockEffectiveMinDurationS = 0.06; // 本竿累计有效游戏音频时长下限（60 ms，过滤偶发单块 POP 毛刺后才信任静默提前收竿）

// 咬钩入水大水花声检测 DSP 常量（真机 48kHz 音频标定：
// 真实咬钩为 500-12000Hz 宽带白水飞溅，在 2.5-6kHz (hi1 >= 9x) 与 6-12kHz (hi2 >= 6.5x) 同步剧烈爆发，
// 且 B/H1 严格落在 [1.15, 6.0]，可在瀑布/钢琴 BGM/碰钩声下高召回零误报，并具音量尺度不变性）：
inline constexpr double kBiteBandLowHz = 500.0;             // 咬钩主水花频段下限
inline constexpr double kBiteMid1HighHz = 1200.0;           // 咬钩中低频核心上限
inline constexpr double kBiteBandHighHz = 2500.0;           // 咬钩主水花频段上限
inline constexpr double kBiteHi2LowHz = 6000.0;             // 咬钩高频水花嘶嘶声下限（过滤钢琴/低中频水声）
inline constexpr double kBiteHi2HighHz = 12000.0;           // 咬钩高频水花嘶嘶声上限
inline constexpr std::size_t kBiteSmoothHops = 6;           // 30 ms 持续滑动平均窗（6 * 5 ms）
inline constexpr std::size_t kBiteBaselineFrames = 240;     // 1.2 s 稳健本底窗口
inline constexpr std::size_t kBiteBaselineMinFrames = 40;   // 0.2 s 最小平静本底帧数
inline constexpr double kBiteAbsEnergyMin = 0.20;           // 绝对能量底噪门限（防纯静音误触）
inline constexpr double kBiteZMin = 8.0;                    // 500-2500Hz 稳健 MAD Z 分数下限
inline constexpr double kBiteRatioMin = 3.5;                // 500-2500Hz 相对本底倍率下限
inline constexpr double kBiteMid1RatioMin = 2.5;            // 500-1200Hz 相对本底倍率下限
inline constexpr double kBiteHiRatioMin = 9.0;              // 2500-6000Hz 同步宽带水花倍率下限（过滤 BGM 起伏与轻水波）
inline constexpr double kBiteHi2RatioMin = 6.5;             // 6000-12000Hz 同步高频白水花倍率下限（过滤钢琴/短促碰钩）
inline constexpr double kBiteMidOverHiMin = 1.15;           // 500-2500Hz 主水花必须强于 2500-6000Hz（过滤低底噪下高频碰钩旁瓣）
inline constexpr double kBiteMidOverHiMax = 6.0;            // 500-2500Hz 不得远强于 2500-6000Hz（过滤低中频钢琴/闷水声误触）
inline constexpr double kBiteBaselineStartAfterReleaseS = 0.65; // 抛竿入水飞溅衰减后开始采样平静本底

// 单竿等咬钩期间音频采集电平与 DSP 判决诊断统计（每次 AudioKnockGate::arm() 时重置）。
struct AudioCastDiagStats {
    std::uint64_t blocks = 0;           // 收到音频块数（48kHz 归整后）
    std::uint64_t nonzero_blocks = 0;   // 含非零采样的块数
    std::uint64_t effective_blocks = 0; // 达到有效游戏音频电平门槛的块数
    double rms_max = 0.0;               // 本竿最大块 RMS
    double peak_max = 0.0;              // 本竿最大绝对采样峰值
    double knock_peak_max = 0.0;        // 候选形态校验中 2.5-6kHz 带通 1ms 包络最大峰值
    double high_frac_max = 0.0;         // 5ms FFT 帧中 2.5-6kHz 能量占比最大值
    double z_max = 0.0;                 // 2.5-6kHz 相对本底 MAD Z 分数最大值
    std::uint64_t cand_cnt = 0;         // 通过不应期进入形态校验的碰钩候选数
    std::uint64_t shape_rej_abs = 0;    // 因带通峰值 < kKnockAbsPeakMin 拒收次数
    std::uint64_t shape_rej_dur = 0;    // 因持续时长不在 [8, 26]ms 拒收次数
    std::uint64_t shape_rej_bounce = 0; // 因二次弹跳比 < kKnockBounceMin 拒收次数
    std::uint64_t shape_rej_valley = 0; // 因主峰与弹跳间无足够波谷拒收次数
    std::uint64_t shape_rej_crest = 0;  // 因 2.5-6kHz 谱峰因子 < kKnockSpectralCrestMin 拒收次数
    std::uint64_t shape_rej_hi2 = 0;    // 因 6-12kHz/2.5-6kHz 比值 > kKnockHi2OverKnockMax 拒收次数
    double bite_s_max = 0.0;            // 咬钩主水花频段 500-2500Hz 30ms 平滑能量最大值
    double bite_ratio_m1_max = 0.0;     // 500-1200Hz 相对本底最大倍率
    double bite_ratio_hi1_max = 0.0;    // 2500-6000Hz 相对本底最大倍率
    double bite_ratio_hi2_max = 0.0;    // 6000-12000Hz 相对本底最大倍率
    std::uint64_t knock_hits = 0;       // 本竿（飞溅屏蔽期后）确认计入的碰钩次数
    std::uint64_t bite_hits = 0;        // 本竿（飞溅屏蔽期后）确认触发的咬钩大水花次数
};

// 等咬钩阶段音频门控抽象接口（支持生产实时音频采集与离线单测 Mock 注入）。
class IKnockGate {
public:
    virtual ~IKnockGate() = default;

    // 抛钩落水时调用：重置计数并屏蔽入水飞溅期 (released_at_s + 0.9s)。
    virtual void arm(double released_at_s) = 0;

    // 结束等咬钩阶段时解除上膛：关闭 200Hz FFT 计算并清理检测器缓冲。
    virtual void disarm() {}

    // 当前是否处于上膛监听状态。
    virtual bool is_armed() const { return false; }

    // 当前音频流是否存活（采集活跃且持续收到非零音频块；不等同于达到有效游戏音量）。
    virtual bool available(double now_s) const = 0;

    // 当前音频电平是否达到有效游戏信号门槛、允许信任静默提前收竿。
    // 默认跟随 available(now_s) 以兼容离线 Mock 门控；AudioKnockGate 覆写为严格电平校验以杜绝 1-LSB 假活跃误收竿。
    virtual bool silence_retract_trusted(double now_s) const { return available(now_s); }

    // 自本次 arm() 屏蔽期结束后累计听到的有效碰钩声次数。
    virtual int knocks() const = 0;

    // 距最近一次有效碰钩声（若尚未听到则距屏蔽期结束）经过的静默秒数。
    virtual double silent_seconds(double now_s) const = 0;

    // 自本次 arm() 屏蔽期结束后是否已检测到真实咬钩大水花声（零延迟主触发信号）。
    virtual bool bite_detected() const { return false; }

    // 返回本竿（或最近一竿）音频电平与 DSP 诊断统计快照。
    virtual AudioCastDiagStats cast_diag_stats() const { return {}; }
};

// 纯 C++ 实时碰钩声 + 咬钩水花声联合检测器（复用同一 5ms 步进 512 点汉宁 FFT，零额外 FFT 开销）。
class KnockDetector {
public:
    explicit KnockDetector(int sample_rate_hz = kKnockSampleRateHz);

    void reset();
    void reset_bite_state();
    void clear_pending_candidates() noexcept { pending_.clear(); }
    void reset_diag_stats() noexcept {
        diag_ = AudioCastDiagStats{};
        bite_diag_s_peak_ = 0.0;
    }
    void set_bite_gate(bool allow_baseline, bool allow_trigger) noexcept {
        bite_allow_baseline_ = allow_baseline;
        bite_allow_trigger_ = allow_trigger;
    }

    // 喂入单声道 float32 PCM（[-1, 1]），返回本批确认的碰钩事件时间戳（单位：流内秒，或相对 now_s）。
    std::vector<double> feed(const float* samples, std::size_t count);

    bool bite_detected() const noexcept { return bite_detected_; }
    int sample_rate_hz() const noexcept { return sample_rate_; }
    double stream_time_s() const noexcept { return static_cast<double>(total_samples_) / sample_rate_; }
    std::uint64_t hop_fft_count() const noexcept { return hop_fft_count_; }
    const AudioCastDiagStats& diag_stats() const noexcept { return diag_; }

private:
    enum class KnockShapeVerdict : std::uint8_t {
        Accepted = 0,
        TooShortClip,
        RejectedAbs,
        RejectedDuration,
        RejectedBounce,
        RejectedValley,
        RejectedCrest,
        RejectedHi2,
    };

    struct PendingCandidate {
        std::int64_t centre_sample = 0;
        std::int64_t ready_sample = 0;
    };

    // 固定容量定长环形缓冲：预分配一次后零节点堆分配，消除 std::deque 200Hz 抖动。
    struct FixedRing {
        std::vector<double> data;
        std::size_t head = 0;
        std::size_t count = 0;
        double running_sum = 0.0;

        void init(std::size_t cap) {
            data.assign(cap, 0.0);
            clear();
        }
        void clear() noexcept {
            head = 0;
            count = 0;
            running_sum = 0.0;
        }
        std::size_t size() const noexcept { return count; }
        double push(double v) noexcept {
            const std::size_t cap = data.size();
            if (cap == 0) return v;
            if (count < cap) {
                const std::size_t tail = (head + count) % cap;
                data[tail] = v;
                ++count;
                running_sum += v;
            } else {
                running_sum -= data[head];
                data[head] = v;
                running_sum += v;
                head = (head + 1) % cap;
            }
            return running_sum / static_cast<double>(count);
        }
        void copy_to(std::vector<double>& out) const {
            out.clear();
            const std::size_t cap = data.size();
            for (std::size_t i = 0; i < count; ++i) {
                out.push_back(data[(head + i) % cap]);
            }
        }
    };

    void init_hop_fft_plan();
    void run_hop_fft_f32(std::vector<std::complex<float>>& a) const noexcept;
    void process_hop(std::int64_t hop_end_sample);
    KnockShapeVerdict check_shape(std::int64_t centre_sample, double* out_peak) const;
    void extract_ring_slice(std::int64_t start_sample, std::size_t length, std::vector<float>& out) const;

    int sample_rate_ = kKnockSampleRateHz;
    std::size_t hop_samples_ = 240;
    std::size_t win_samples_ = 480;
    std::size_t fft_hop_n_ = 512;
    std::size_t lookahead_samples_ = 3840;
    std::size_t pre_samples_ = 1440;
    std::size_t ring_cap_ = 14400;

    // 预计算的 512 点单精度 FFT 位反转/旋转因子表与频带 bin 范围（运行时零三角函数、零堆分配）
    std::vector<std::size_t> hop_bitrev_;
    std::vector<std::complex<float>> hop_twiddles_;
    std::size_t knock_bin_lo_ = 0;
    std::size_t knock_bin_hi_ = 0;
    std::size_t bite_bin_lo_ = 0;
    std::size_t bite_bin_hi_ = 0;
    std::size_t bite_m1_bin_hi_ = 0;
    std::size_t bite_hi2_bin_lo_ = 0;
    std::size_t bite_hi2_bin_hi_ = 0;

    std::vector<float> hann_;
    std::vector<float> ring_;
    std::size_t ring_write_ = 0;
    std::int64_t total_samples_ = 0;
    std::int64_t next_hop_end_ = 480;
    std::uint64_t hop_fft_count_ = 0;

    // 预分配热路径工作区，消除 200Hz process_hop 每拍堆分配
    std::vector<std::complex<float>> hop_spec_;
    std::vector<double> median_scratch_;
    mutable std::vector<float> shape_clip_;
    mutable std::vector<std::complex<double>> shape_buf_;
    mutable std::vector<double> shape_env_;
    mutable std::vector<std::complex<float>> shape_pspec_;

    FixedRing baseline_;
    std::deque<PendingCandidate> pending_;
    double last_knock_stream_s_ = -1e9;

    // 咬钩大水花声检测状态（30ms 滑动均值 + 1.2s 平静本底）
    bool bite_allow_baseline_ = true;
    bool bite_allow_trigger_ = true;
    bool bite_detected_ = false;
    FixedRing bite_smooth_m1_;
    FixedRing bite_smooth_band_;
    FixedRing bite_smooth_hi1_;
    FixedRing bite_smooth_hi2_;
    FixedRing bite_base_m1_;
    FixedRing bite_base_band_;
    FixedRing bite_base_hi1_;
    FixedRing bite_base_hi2_;

    AudioCastDiagStats diag_{};
    double bite_diag_s_peak_ = 0.0;
};

// 线程安全实时碰钩声 + 咬钩声门控（承接 Android AudioRecord / MediaProjection PCM 推送）。
class AudioKnockGate final : public IKnockGate {
public:
    AudioKnockGate() = default;

    void set_stream_active(bool active, double now_s);
    void feed_pcm16(const std::int16_t* samples, std::size_t count, int sample_rate_hz, double now_s);
    void feed_float(const float* samples, std::size_t count, int sample_rate_hz, double now_s);

    void arm(double released_at_s) override;
    void disarm() override;
    bool is_armed() const override;
    bool available(double now_s) const override;
    bool silence_retract_trusted(double now_s) const override;
    int knocks() const override;
    double silent_seconds(double now_s) const override;
    bool bite_detected() const override;
    AudioCastDiagStats cast_diag_stats() const override;

    bool stream_active() const;
    double last_rms() const;
    std::uint64_t hop_fft_count() const;

private:
    bool available_locked(double now_s) const noexcept;
    void feed_float_locked(const float* samples, std::size_t count, int sample_rate_hz, double now_s);
    void feed_48k_locked(const float* samples, std::size_t count, double now_s);

    mutable std::mutex mu_;
    KnockDetector detector_{kKnockSampleRateHz};
    // 显式上膛门控：构造默认 false；未上膛时 feed_pcm16/feed_float/feed_48k_locked O(1) 返回，零 200Hz FFT
    std::atomic<bool> armed_atomic_{false};
    bool armed_ = false;
    std::vector<float> pcm_scratch_;
    std::vector<float> resample_scratch_;
    bool stream_active_ = false;
    double stream_started_s_ = 0.0;
    double last_signal_s_ = -1e9;
    double last_rms_ = 0.0;

    double armed_at_s_ = 0.0;
    double ignore_until_s_ = 0.0;
    double last_knock_s_ = -1e9;
    int knock_count_ = 0;
    bool bite_detected_ = false;
    std::uint64_t effective_samples_in_cast_ = 0;
    AudioCastDiagStats cast_diag_{};
};

// 进程内全局碰钩声门控单例（Android 侧经 petit_agent_inproc_feed_audio_pcm16 推流）。
AudioKnockGate& global_knock_audio_gate() noexcept;

} // namespace petit
