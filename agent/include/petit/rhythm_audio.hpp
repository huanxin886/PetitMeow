#pragma once

#include <array>
#include <atomic>
#include <complex>
#include <cstddef>
#include <cstdint>
#include <deque>
#include <filesystem>
#include <map>
#include <mutex>
#include <optional>
#include <string>
#include <string_view>
#include <utility>
#include <vector>

#include "petit/coord_mapper.hpp"
#include "petit/exploration_vision.hpp"
#include "petit/image.hpp"
#include "petit/resource_resolver.hpp"
#include "petit/types.hpp"

namespace petit {

// ============================================================================
// 上游 MaaPetit PR #145 节奏挑战音频识别核心常量（对齐 rhythm_audio / rhythm_charts /
// rhythm_chart_tracker / rhythm_song_card / rhythm_audio_runtime）
// ============================================================================

inline constexpr int kRhythmSampleRate = 48000;
inline constexpr int kRhythmHpssSampleRate = 22050;
inline constexpr double kRhythmBandLowHz = 300.0;
inline constexpr double kRhythmBandHighHz = 6000.0;
inline constexpr double kRhythmPreS = 0.15;
inline constexpr double kRhythmPostS = 0.25;
inline constexpr std::size_t kRhythmTemplateLen = 19200;     // 0.40 s @ 48 kHz
inline constexpr std::size_t kRhythmHpssTemplateLen = 8820;  // 0.40 s @ 22.05 kHz
inline constexpr std::size_t kRhythmHop = 960;               // 20 ms @ 48 kHz
inline constexpr std::size_t kRhythmWindowLen = kRhythmTemplateLen + kRhythmHop;

inline constexpr double kRhythmWhooshPreS = 0.08;
inline constexpr double kRhythmWhooshThr = 0.50;
inline constexpr double kRhythmWhooshMinGapS = 3.0;
inline constexpr double kRhythmCountdownThr = 0.60;
inline constexpr double kRhythmCountdownMinGapS = 0.30;
inline constexpr double kRhythmCountdownMaxGapS = 1.00;

inline constexpr double kRhythmRawFloor = 0.40;
inline constexpr double kRhythmRawAcceptA = 0.55;
inline constexpr double kRhythmRawAcceptW = 0.45;
inline constexpr double kRhythmRawAcceptD = 0.55;
inline constexpr double kRhythmHpssThrA = 0.55;
inline constexpr double kRhythmHpssThrW = 0.50;
inline constexpr double kRhythmHpssThrD = 0.55;
inline constexpr double kRhythmHpssWinS = 2.0;
inline constexpr double kRhythmVerifyDelayS = 0.30;
inline constexpr double kRhythmNoteMinGapS = 0.12;

// A 模板参考点晚于实际发声约一个十六分音符（-136.3 ms），W/D 无偏移。
inline constexpr double kRhythmKeyOffsetA = -0.1363;
inline constexpr double kRhythmKeyOffsetW = 0.0;
inline constexpr double kRhythmKeyOffsetD = 0.0;

inline constexpr double kRhythmDefaultBarS = 2.181;
inline constexpr double kRhythmEvidenceBinS = 0.005;
inline constexpr double kRhythmEvidenceSec = 8.0;

// 谱面格位模型：slot 0 位于 LISTEN whoosh 后 1 拍（4 个十六分），槽位范围 [0, 11.5]。
inline constexpr int kRhythmSlotOffset = 4;
inline constexpr int kRhythmSlots = 12;
inline constexpr int kRhythmColumns = 2 * kRhythmSlots;  // 24 个半十六分列
inline constexpr double kRhythmDeltaA = -0.024;
inline constexpr double kRhythmDeltaD = -0.034;
inline constexpr double kRhythmDeltaW = -0.050;
inline constexpr double kRhythmMatchTolSlots = 0.35;
inline constexpr double kRhythmKeyScoreSlots = 0.35;
inline constexpr double kRhythmWeakScore = 0.40;
inline constexpr double kRhythmNoEvidence = 0.30;

// #1237 视觉对齐内置谱面 + whoosh 晚起校时 + 70ms 截屏延迟补偿常量
inline constexpr double kRhythmStartEarlyS = 0.5;
inline constexpr double kRhythmStartLateS = 0.15;
inline constexpr int kRhythmWhooshTimingMin = 2;
inline constexpr double kRhythmVisionCaptureLagS = 0.07;
inline constexpr double kRhythmVisionGridLagS = 0.027;
inline constexpr double kRhythmVisionNoteScore = 0.52;
inline constexpr double kRhythmVisionUnseenScore = 0.35;
inline constexpr double kRhythmVisionScoreTolS = 0.05;
inline constexpr int kRhythmVisionUnmatchedMin = 2;
// 视觉姿态识别滞后（A/W/D，分别对应常规姿态 POSE 与同键连击 RETRIG）
inline constexpr std::array<double, 3> kRhythmVisionOnsetLagPose{0.035, 0.022, 0.019};
inline constexpr std::array<double, 3> kRhythmVisionOnsetLagRetrig{0.033, 0.050, 0.026};

// 曲目卡声纹检测常量
inline constexpr int kSongCardCueNfft = 2048;
inline constexpr double kSongCardCueFmin = 200.0;
inline constexpr double kSongCardCueFmax = 12000.0;
inline constexpr int kSongCardCueBands = 32;
inline constexpr double kSongCardCueFloor = 1e-3;
inline constexpr double kSongCardCueMinStdDb = 2.0;
inline constexpr double kSongCardCueThr = 0.70;
inline constexpr double kSongCardCueLeadS = 0.10;
inline constexpr double kSongCardCueRefractoryS = 10.0;

// 运行时门控常量
inline constexpr double kRhythmPrerollS = 2.6;
inline constexpr double kRhythmCountdownWinS = 6.0;
inline constexpr double kRhythmSilentCheckMinS = 2.0;
inline constexpr double kRhythmSilentPeak = 1e-5;
inline constexpr int kRhythmLockedUnheardLimit = 2;

// ============================================================================
// 基础 DSP 与 NumPy .npy 解析工具（零外部依赖）
// ============================================================================

struct NpyMatrix {
    std::size_t rows = 0;
    std::size_t cols = 0;
    std::vector<double> data;  // row-major, size == rows * cols
};

Result<std::vector<double>> load_npy_1d(const std::filesystem::path& path);
Result<NpyMatrix> load_npy_2d(const std::filesystem::path& path);

// 4 阶 Butterworth 带通滤波器截断脉冲响应（对齐 scipy.signal.butter + sosfilt）。
std::vector<double> butter_bandpass_ir(int order, double low_hz, double high_hz, double fs_hz);

// 统一分块 Overlap-Save 流式相关器（每块 1 次正 FFT + 频域乘加 + 每模板 1 次逆 FFT）。
class BlockCorrelator {
public:
    BlockCorrelator() = default;
    BlockCorrelator(const std::vector<std::vector<double>>& templates, std::size_t block_size);

    void reset();
    // 输入长度为 block_size 的块，返回每个模板对应的 block_size 个相关输出。
    std::vector<std::vector<double>> process(const double* block, std::size_t count);

    bool ready() const noexcept { return block_size_ > 0 && !tpl_spectra_.empty(); }
    std::size_t block_size() const noexcept { return block_size_; }

private:
    std::size_t block_size_ = 0;
    std::size_t nfft_ = 0;
    std::size_t num_parts_ = 0;
    std::vector<double> prev_block_;
    std::vector<std::vector<std::complex<double>>> ring_fft_;
    std::size_t ring_head_ = 0;
    // tpl_spectra_[tpl_idx][part_idx][bin]
    std::vector<std::vector<std::vector<std::complex<double>>>> tpl_spectra_;
};

// 离线 FFT 有效归一化互相关（模板需已零均值单位范数）与峰值搜索。
std::vector<double> ncc_valid(const std::vector<double>& signal, const std::vector<double>& unit_tpl);
std::vector<std::size_t> find_peaks_1d(const std::vector<double>& x, double height, std::size_t distance);
std::vector<double> fir_filter_offline(const std::vector<double>& signal, const std::vector<double>& ir);
std::vector<double> resample_48k_to_22k(const std::vector<double>& x48);
std::vector<double> hpss_percussive(const std::vector<double>& x22);

// ============================================================================
// 流式音频音符与 whoosh 检测器
// ============================================================================

struct RhythmAudioNote {
    double t_s = 0.0;                 // 校正后的发声时间（音频时钟，秒）
    RhythmPose key = RhythmPose::A;   // A / W / D
    double score = 0.0;
    bool from_hpss = false;
};

// 谱面追踪器共用按键证据接口（音频 KeyEvidence 与视觉 VisionEvidence 共用）。
class IRhythmEvidence {
public:
    virtual ~IRhythmEvidence() = default;
    virtual double final_until(int key_idx) const = 0;
    virtual double score(int key_idx, double t_s, double tol_s) const = 0;
};

// 将 A/W/D 三键的实时 NCC 分数按 5 ms 分箱最大值池化（保留最近 8 秒）。
class KeyEvidence : public IRhythmEvidence {
public:
    explicit KeyEvidence(double seconds = kRhythmEvidenceSec,
                         double bin_s = kRhythmEvidenceBinS,
                         int rate_hz = kRhythmSampleRate);

    void reset();
    void add(int key_idx, double t0_s, const double* values, std::size_t count);
    double final_until(int key_idx) const override;
    double score(int key_idx, double t_s, double tol_s) const override;

    static int pose_to_key_idx(RhythmPose pose) noexcept;
    static RhythmPose key_idx_to_pose(int idx) noexcept;
    static double key_time_offset(int idx) noexcept;
    static double key_delta(int idx) noexcept;

private:
    double bin_s_ = kRhythmEvidenceBinS;
    int rate_hz_ = kRhythmSampleRate;
    std::size_t size_ = 1600;
    std::array<std::vector<float>, 3> bins_;
    std::array<std::optional<std::int64_t>, 3> newest_;
    std::array<double, 3> final_until_{{-1e18, -1e18, -1e18}};
};

// #1237 视觉解析音符证据（用于 Vision 模式下对齐 24 张内置谱面）。
class VisionEvidence : public IRhythmEvidence {
public:
    void reset();
    void add_round(const std::vector<RhythmAudioNote>& detections,
                   std::pair<double, double> seen_span,
                   double until_s);

    double final_until(int key_idx) const override;
    double score(int key_idx, double t_s, double tol_s) const override;
    const std::vector<RhythmAudioNote>& detections() const noexcept { return detections_; }

private:
    std::vector<RhythmAudioNote> detections_;
    std::array<std::vector<double>, 3> times_;
    std::vector<std::pair<double, double>> seen_;
    double until_ = -1e18;
};

class RhythmAudioDetector {
public:
    RhythmAudioDetector() = default;

    // 从 ResourceResolver（audio/rhythm/{a,w,d,whoosh,countdown_beep}.npy）加载模板。
    Result<bool> load_from_resolver(const ResourceResolver& resolver);
    // 直接从目录加载（供离线单元测试使用）。
    Result<bool> load_from_dir(const std::filesystem::path& dir);

    void set_hpss_enabled(bool enabled) noexcept { hpss_enabled_ = enabled; }
    bool ready() const noexcept { return ready_; }
    void reset(double default_bar_s = kRhythmDefaultBarS);

    // 喂入 20 ms（960 采样 @ 48 kHz）音频块，t_s 为块起始时间戳（秒）。
    std::vector<RhythmAudioNote> feed_block(const double* chunk,
                                            std::size_t count,
                                            double t_s,
                                            bool run_review = true);

    std::vector<RhythmAudioNote> service_pending(double now_s);

    // 离线扫描 3-2-1 倒计时蜂鸣（返回 (时间, 峰值分数)）。
    std::vector<std::pair<double, double>> detect_countdown_beeps(
        const std::vector<double>& audio48,
        double t0_s,
        double threshold = kRhythmCountdownThr) const;

    const KeyEvidence& evidence() const noexcept { return evidence_; }
    const std::vector<RhythmAudioNote>& notes() const noexcept { return notes_; }
    const std::vector<double>& whooshes() const noexcept { return whooshes_; }
    std::optional<double> listen_start() const noexcept { return listen_start_; }
    double bar_s() const noexcept { return bar_s_; }

private:
    struct PendingWeak {
        double t_ref_s = 0.0;
        int key_idx = 0;
        double raw_score = 0.0;
        double ready_s = 0.0;
    };

    void emit_note(double t_ref_s, int key_idx, double score, bool from_hpss,
                   std::vector<RhythmAudioNote>& out);
    double hpss_score_candidate(double t_ref_s, int key_idx, double now_s) const;

    bool ready_ = false;
    bool hpss_enabled_ = true;
    double default_bar_s_ = kRhythmDefaultBarS;
    double bar_s_ = kRhythmDefaultBarS;

    std::array<std::vector<double>, 3> t48_;
    std::array<std::vector<double>, 3> t22_;
    std::vector<double> whoosh_tpl_;
    std::vector<double> countdown_tpl_;
    std::vector<double> ir48_;
    std::vector<double> ir22_;

    BlockCorrelator band_filter_;
    BlockCorrelator correlator_;

    std::deque<double> signal_hist_;
    std::deque<double> raw_hist_;
    std::array<std::deque<double>, 3> key_ncc_hist_;
    std::deque<double> whoosh_ncc_hist_;
    std::size_t total_signal_samples_ = 0;
    std::size_t total_raw_samples_ = 0;
    std::size_t whoosh_lags_ = 0;

    std::array<std::pair<double, double>, 3> prev_key_{};
    std::pair<double, double> prev_whoosh_{0.0, 0.0};
    double whoosh_peak_s_ = -1e9;
    double last_whoosh_s_ = -1e9;
    std::optional<double> listen_start_;
    std::vector<double> whooshes_;
    std::vector<RhythmAudioNote> notes_;
    std::array<std::deque<double>, 3> recent_note_t_;
    std::vector<PendingWeak> pending_;
    KeyEvidence evidence_;
};

// ============================================================================
// 预编码谱面库（resource/audio/rhythm/charts.json）与多假设谱面追踪器
// ============================================================================

struct ChartNote {
    double slot = 0.0;  // 0 .. 11.5 (半十六分格位)
    char cls = 'X';     // 'X' / 'Y' / 'Z'
    bool unsure = false;
};

struct ChartRound {
    std::vector<ChartNote> notes;
    std::string pattern;
};

struct RhythmChart {
    int number = 0;  // 1-based
    std::string song;
    std::string level;  // "easy" | "normal" | "hard"
    double bar_s = 0.0;
    std::vector<double> count_in;
    std::vector<ChartRound> rounds;

    std::string title() const;
    std::size_t note_count() const;
};

struct RhythmChartLibrary {
    int version = 1;
    std::vector<RhythmChart> charts;

    const RhythmChart* find(std::string_view song, std::string_view level) const;
    static Result<RhythmChartLibrary> load_file(const std::filesystem::path& path);
    static Result<RhythmChartLibrary> load_from_resolver(const ResourceResolver& resolver);
};

struct KeyAssignment {
    std::map<char, int> cls_to_key;  // 'X'/'Y'/'Z' -> 0(A)/1(W)/2(D)
    double lead = 0.0;
};

KeyAssignment assign_chart_keys(const std::vector<std::array<double, 3>>& note_scores,
                                std::string_view pattern);
std::vector<double> count_in_beats(const std::vector<const RhythmChart*>& charts);
double opening_banner_beat(const std::vector<double>& counts);

struct PlanNote {
    double slot = 0.0;
    char cls = 'X';
    double t_s = 0.0;                 // 音频时钟上的 LISTEN 网格时间
    RhythmPose key = RhythmPose::A;
    bool heard = false;
    std::array<double, 3> scores{0.0, 0.0, 0.0};
};

struct RoundPlan {
    const RhythmChart* chart = nullptr;
    int chart_round = 0;
    int tracker_round = 0;
    double listen_s = 0.0;
    double bar_s = 0.0;
    std::vector<PlanNote> notes;
    bool locked = false;
    bool provisional = false;
    double lead = 0.0;
    int misses = 0;
    int extras = 0;
    int candidates = 0;
    double margin = 0.0;
    bool conflict = false;
    double correction_s = 0.0;

    std::string label() const;
};

struct ChartRejection {
    std::string label;
    std::string reason;  // "lead" | "misses" | "extras" | "unheard" | "none" | "unplaced"
    double lead = 0.0;
    int misses = 0;
    int extras = 0;
};

struct RhythmChartTrackerConfig {
    std::array<double, 3> delta{kRhythmDeltaA, kRhythmDeltaW, kRhythmDeltaD};
    int whoosh_bars = 2;   // 2: 音频每 LISTEN 一次 whoosh；1: 视觉 LISTEN+PLAY 均作参考
    bool fit_notes = true; // 视觉模式下仅用横幅拟合，防止姿态抖动拉偏小节时长
};

class RhythmChartTracker {
public:
    explicit RhythmChartTracker(RhythmChartLibrary library,
                                RhythmChartTrackerConfig config = {});

    void reset();
    void begin(double listen_s,
               bool started_in_play = false,
               bool approximate = false,
               bool listened = false);
    void note_countdown(std::optional<double> period_s);
    bool know(const std::vector<int>& chart_numbers, bool from_start = false);

    std::optional<RoundPlan> evaluate(double listen_s,
                                      double bar_hint_s,
                                      const IRhythmEvidence& evidence,
                                      const std::vector<RhythmAudioNote>& detections,
                                      const std::vector<double>& whooshes);

    bool is_locked() const noexcept { return locked_.has_value(); }
    std::optional<std::pair<const RhythmChart*, int>> locked() const;
    std::optional<std::pair<double, double>> fitted_grid() const noexcept { return fit_; }
    std::optional<std::pair<double, double>> clock(const std::vector<double>& whooshes,
                                                   const std::vector<RhythmAudioNote>& detections) const;
    RoundPlan keys(const RoundPlan& plan, const IRhythmEvidence& evidence) const;
    std::optional<int> countdown_counts(double period_s) const;
    std::vector<const RhythmChart*> known_charts() const;
    std::optional<double> tempo() const;
    std::optional<double> snap_tempo(double bar_s) const;
    std::optional<double> song_end() const;
    int unheard_rounds() const;
    const std::optional<ChartRejection>& last_rejection() const noexcept { return rejection_; }
    const RhythmChartLibrary& library() const noexcept { return library_; }

private:
    struct TempoGrid {
        double anchor_s = 0.0;
        double bar_s = 0.0;
        bool placed = false;
        bool whole = true;
    };

    std::map<int, double> compute_whoosh_timing(const std::vector<double>& whooshes) const;
    void regrid_group(int group_idx, double anchor_s, double bar_s, bool whole);
    void place_timed(const std::vector<double>& whooshes,
                     const std::vector<RhythmAudioNote>& detections);
    TempoGrid compute_grid(int group_idx,
                           const std::vector<double>& whooshes,
                           const std::vector<RhythmAudioNote>& detections) const;
    void refit_locked_grid(const std::vector<double>& whooshes);

    RhythmChartLibrary library_;
    RhythmChartTrackerConfig config_;
    std::vector<std::vector<std::array<bool, kRhythmColumns>>> presence_;
    std::vector<double> group_bar_;
    std::vector<int> group_of_;

    std::optional<double> anchor_s_;
    double anchor_bars_ = 0.0;
    bool approx_ = false;
    std::map<int, double> scored_on_;
    std::vector<std::vector<double>> prior_;
    std::vector<std::vector<bool>> alive_;
    std::vector<std::map<int, std::vector<double>>> round_scores_;
    std::map<int, std::vector<std::pair<double, double>>> fit_points_;
    std::optional<std::pair<double, double>> fit_;
    std::optional<std::pair<int, int>> locked_;  // (chart_idx, first_round)
    std::optional<int> countdown_group_;
    std::vector<int> known_indices_;
    int known_misfits_ = 0;
    std::optional<int> misfit_round_;
    std::map<int, bool> heard_rounds_;
    std::optional<ChartRejection> rejection_;
};

// ============================================================================
// 曲目卡声纹触发（song_card.npy）与 OCR 曲目识别（song_card_header.png）
// ============================================================================

struct SongCard {
    std::vector<int> numbers;  // 命中的 1-based 谱面编号
    std::string song;
    std::string level;         // "" 表示仅读出曲名未读出难度
    double seen_at_s = 0.0;
    double keep_until_s = 0.0;
    std::string raw_text;
    bool opening = true;

    std::string label() const;
};

// #1237 视觉模式谱面对齐器（封装零偏移 ChartTracker + VisionEvidence + 横幅时间轴）。
class RhythmVisionChart {
public:
    RhythmVisionChart(RhythmChartLibrary charts,
                      std::optional<SongCard> song,
                      double entry_ts_s,
                      RhythmBanner initial_phase);

    void on_banner(double t_s, RhythmBanner phase, int round_index);
    std::optional<std::vector<RhythmNote>> plan_round(int round_no,
                                                      double t_listen,
                                                      double t_play,
                                                      double bar_dur,
                                                      const std::vector<RhythmNote>& parsed);

    bool started() const noexcept { return started_; }
    bool card_dropped() const noexcept { return card_dropped_; }
    const std::optional<RoundPlan>& last_plan() const noexcept { return last_plan_; }
    const std::optional<ChartRejection>& last_rejection() const noexcept { return last_rejection_; }

private:
    void start_at(double t_s, RhythmBanner phase, int round_index);

    RhythmChartTracker tracker_;
    VisionEvidence evidence_;
    std::vector<double> banners_;
    std::optional<SongCard> song_;
    double entry_ts_s_ = 0.0;
    RhythmBanner initial_phase_ = RhythmBanner::Listen;
    bool started_ = false;
    bool song_charts_trusted_ = false;
    bool card_dropped_ = false;
    std::optional<RoundPlan> last_plan_;
    std::optional<ChartRejection> last_rejection_;
};

struct MatchedCard {
    std::string song;
    std::string level;
    std::vector<int> numbers;
};

std::optional<MatchedCard> match_song_card_texts(const std::vector<std::string>& texts,
                                                 const RhythmChartLibrary& library);

class SongCardCue {
public:
    SongCardCue() = default;
    Result<bool> load_from_file(const std::filesystem::path& path);
    Result<bool> load_from_resolver(const ResourceResolver& resolver);
    bool ready() const noexcept { return ready_; }
    void reset();

    // 喂入一块音频，命中曲目卡音效时返回曲目卡出现时间（秒）。
    std::optional<double> feed(const double* samples,
                               std::size_t count,
                               double block_t_s,
                               std::int64_t sample_pos,
                               bool gap);

private:
    bool ready_ = false;
    std::size_t n_frames_ = 0;
    std::vector<double> tpl_norm_;  // n_frames_ * 32
    std::vector<double> window_;    // 2048 Hann
    std::array<std::vector<std::size_t>, kSongCardCueBands> band_bins_;
    std::vector<double> samples_;   // 2048 rolling samples
    std::vector<double> frames_;    // ring of n_frames_ * 32
    std::size_t head_ = 0;
    std::size_t count_ = 0;
    std::optional<std::int64_t> next_pos_;
    double last_cue_s_ = -1e18;
};

class IOcrProvider;

class RhythmSongCardReader {
public:
    RhythmSongCardReader() = default;
    void init(const RhythmChartLibrary& library, const ResourceResolver& resolver);
    bool ready() const noexcept { return !header_bgr_.empty() && !library_.charts.empty(); }

    void note_cue(double cue_t_s) noexcept { cue_at_s_ = cue_t_s; }
    double header_score(const ImageView& frame_bgr, const CoordMapper& mapper) const;
    std::optional<SongCard> poll(const ImageView& frame_bgr,
                                 double now_s,
                                 const CoordMapper& mapper,
                                 IOcrProvider* ocr);
    std::optional<SongCard> current(double now_s) const;
    std::optional<SongCard> take(double now_s);

private:
    RhythmChartLibrary library_;
    Image header_bgr_;
    double header_scale_ = 1.0;
    std::optional<SongCard> card_;
    double next_read_s_ = -1e18;
    std::optional<double> cue_at_s_;
};

// ============================================================================
// 全局音频分流中心（承接 Android FishingAudioCapture PCM16 推流，零闲置开销）
// ============================================================================

struct RhythmAudioBlock {
    double t_s = 0.0;                 // 块起始时间戳（秒）
    std::int64_t position = 0;        // 累计采样位置（48 kHz）
    bool gap = false;
    std::array<double, kRhythmHop> samples{};
};

class RhythmAudioHub {
public:
    RhythmAudioHub() = default;

    // 仅在节奏音频监听启用时激活缓冲，避免非节奏任务产生额外内存与 CPU 开销。
    void set_consumer_enabled(bool enabled);
    bool consumer_enabled() const noexcept { return consumer_enabled_.load(std::memory_order_acquire); }

    void set_stream_active(bool active, double now_s);
    void feed_pcm16(const std::int16_t* samples, std::size_t count, int sample_rate_hz, double now_s);
    void feed_float(const float* samples, std::size_t count, int sample_rate_hz, double now_s);

    bool stream_active() const;
    // 返回最近窗口是否有效非静音（至少收集 kRhythmSilentCheckMinS 秒且峰值 >= kRhythmSilentPeak）。
    bool has_audible_recent_audio(double now_s, double window_s = kRhythmCountdownWinS) const;
    // 读取从 cursor_pos 起（或从 since_t_s 起）的所有已缓冲 20 ms 音频块。
    std::vector<RhythmAudioBlock> snapshot_since(double since_t_s) const;
    std::vector<RhythmAudioBlock> read_after(std::int64_t after_position) const;
    std::int64_t latest_position() const;

    void reset_for_test();

private:
    void push_48k_locked(const double* samples, std::size_t count, double now_s);

    std::atomic<bool> consumer_enabled_{false};
    mutable std::mutex mu_;
    bool stream_active_ = false;
    double last_feed_s_ = -1e18;
    std::int64_t total_samples_ = 0;
    std::vector<double> pending_;
    std::deque<RhythmAudioBlock> ring_;  // 保留最近 ~8 秒（400 块）
    static constexpr std::size_t kMaxRingBlocks = 400;
};

RhythmAudioHub& global_rhythm_audio_hub() noexcept;

class RhythmAudioScope {
public:
    explicit RhythmAudioScope(bool enable);
    ~RhythmAudioScope();
    RhythmAudioScope(const RhythmAudioScope&) = delete;
    RhythmAudioScope& operator=(const RhythmAudioScope&) = delete;

private:
    bool active_ = false;
};

// ============================================================================
// 音频运行时与相位时钟（串联 RhythmAudioHub + Detector + ChartTracker + SongCardCue）
// ============================================================================

inline constexpr double kRhythmAudioReplayBiasS = -0.130;
inline constexpr double kRhythmChartLateSkipS = 0.050;
inline constexpr double kSongStartS = 15.0;
inline constexpr double kRhythmBannerLagS = -0.02;
inline constexpr double kRhythmBannerWhooshEarlyS = 0.5;
inline constexpr double kRhythmBannerWhooshLateS = 0.15;
inline constexpr double kRhythmPlayWhooshMinBarS = 1.5;
inline constexpr double kRhythmPlayWhooshMaxBarS = 4.0;
inline constexpr double kRhythmBannerStartWaitS = 0.6;
inline constexpr double kRhythmCountInThr = 0.35;
inline constexpr int kRhythmCountInMinBeeps = 2;
inline constexpr double kRhythmCountInTolS = 0.03;
inline constexpr double kRhythmCountInLagS = 0.014;
inline constexpr double kRhythmSongEndGraceS = 0.1;
inline constexpr int kRhythmLockedUnheardRounds = 2;
inline constexpr double kRhythmPhaseEndSilenceBars = 3.0;
inline constexpr double kRhythmStartSilenceGraceS = 20.0;
inline constexpr double kRhythmWhooshTempoMinGapS = 3.0;
inline constexpr double kRhythmWhooshTempoMaxGapS = 6.5;
inline constexpr double kRhythmPhaseAnchorTolS = 0.3;
inline constexpr double kRhythmTempoWeightStart = 0.3;
inline constexpr double kRhythmTempoWeightMin = 0.01;
inline constexpr double kRhythmTempoWeightDecayBars = 34.0;

enum class RhythmAudioPhase {
    None,
    Listen,
    Play,
    End,
};

// 从 3-2-1 倒计时蜂鸣列表拟合首轮 LISTEN whoosh 起点（返回 (start_s, beep_count)）。
std::optional<std::pair<double, int>> count_in_start(
    const std::vector<std::pair<double, double>>& beeps,
    const std::vector<double>& counts,
    double beat_s,
    double near_s);

// 从 3-2-1 倒计时蜂鸣列表估算 (beat_zero_s, beat_period_s)。
std::optional<std::pair<double, double>> beat_from_countdown_beeps(
    const std::vector<std::pair<double, double>>& beeps);

// 音符吸附到全局节拍网格或单小节 16 分网格。
RhythmAudioNote snap_note_to_beat(const RhythmAudioNote& note,
                                  double beat_zero_s,
                                  double beat_period_s);
RhythmAudioNote snap_note_to_grid(const RhythmAudioNote& note,
                                  double bar_start_s,
                                  double bar_s);

// 单轮小节时长异常保护（防漏识别切换导致 2-3 倍小节）。
std::pair<double, bool> sanitize_rhythm_bar_duration(double bar_dur_s,
                                                     const std::vector<double>& measured_bars_s,
                                                     std::optional<double> reference_bar_s = std::nullopt);

class RhythmAudioRuntime {
public:
    RhythmAudioRuntime() = default;

    // 从 ResourceResolver 加载模板、谱面库和曲目卡声纹，绑定音频分流中心。
    Result<bool> init_from_resolver(const ResourceResolver& resolver,
                                    RhythmAudioHub* hub = &global_rhythm_audio_hub());
    // 从指定目录加载（供离线单测使用）。
    Result<bool> init_from_dir(const std::filesystem::path& audio_dir,
                               RhythmAudioHub* hub = &global_rhythm_audio_hub());

    bool ready() const noexcept { return detector_.ready(); }
    bool available() const noexcept;
    const std::string& error() const noexcept { return session_error_; }

    // 曲目间调用：消费新音频块检测曲目卡出现音效（非阻塞）。
    std::optional<double> song_card_cue();

    // 开始一场节拍演奏：检查静音、扫描 3-2-1 倒计时、注入曲目卡先验并回放 pre-roll。
    bool begin_session(double now_s,
                       std::optional<double> initial_ts_s = std::nullopt,
                       RhythmBanner initial_phase = RhythmBanner::Listen,
                       const std::optional<SongCard>& song = std::nullopt);
    void end_session();

    // 从音频中心同步排空新到达的 20 ms 音频块。
    void drain();

    // 合成横幅相位（Listen / Play / End / None）。
    RhythmAudioPhase banner_phase(double now_s);
    // 查询当前 LISTEN 小节的预编码谱面计划。
    std::optional<RoundPlan> chart_round(double start_s, double bar_s);
    // 用当前最新声学证据刷新谱面计划中的按键分配。
    RoundPlan chart_keys(const RoundPlan& plan);
    // 查询当前 LISTEN 小节的检出音符（吸附到节拍网格）。
    std::vector<RhythmAudioNote> notes_for_session(double start_s, double bar_s);
    std::vector<RhythmAudioNote> notes_for_window(double start_s, double bar_s);

    std::optional<double> clock_offset() const noexcept { return clock_offset_; }
    std::optional<double> banner_delay() const noexcept { return banner_delay_; }
    const std::string& phase_source() const noexcept { return phase_source_; }
    std::optional<int> count_in_beeps() const noexcept { return count_in_beeps_; }
    std::optional<double> beat_period() const noexcept { return beat_period_; }
    std::optional<double> bar_period() const;
    std::optional<double> last_note_at() const;
    std::optional<ChartRejection> chart_rejection() const;
    bool has_known_charts() const;
    const RhythmChartLibrary& library() const noexcept { return library_; }

private:
    double preroll_since(double now_s) const;
    void feed_block_with_gap_fill(const RhythmAudioBlock& block);
    std::vector<double> valid_whooshes(double bar_s) const;
    std::optional<double> beat_bar() const;
    std::optional<double> session_bar(std::optional<double> estimate) const;
    double listen_start(double t_s, double bar_s) const;
    std::optional<double> update_tempo(const std::vector<double>& valid);
    void refresh_beat(double bar_s, std::optional<double> start_s);
    bool start_clock(double now_s, const std::vector<double>& valid, double bar_s);
    std::optional<std::pair<double, int>> detect_count_in_start(double shown_s) const;
    void start_phase(double origin_s, std::string source, std::optional<double> play_start_s = std::nullopt);

    RhythmAudioHub* hub_ = nullptr;
    RhythmAudioDetector detector_;
    RhythmChartLibrary library_;
    std::unique_ptr<RhythmChartTracker> tracker_;
    SongCardCue card_cue_;

    bool active_ = false;
    std::int64_t cue_cursor_pos_ = -1;
    std::int64_t session_cursor_pos_ = -1;
    std::optional<std::int64_t> next_position_;

    std::string session_error_;
    std::optional<double> beat_period_;
    std::optional<double> beat_zero_;
    std::optional<int> beats_per_bar_;
    std::optional<double> tempo_last_whoosh_;
    int tempo_intervals_ = 0;

    std::optional<double> initial_ts_;
    RhythmBanner initial_phase_ = RhythmBanner::Listen;
    std::optional<double> clock_offset_;
    std::optional<double> phase_origin_;
    std::string phase_source_;
    std::optional<double> banner_delay_;
    std::optional<std::pair<std::vector<double>, double>> count_in_;
    std::optional<int> count_in_beeps_;
    double opening_lag_s_ = 0.0;
};

}  // namespace petit
