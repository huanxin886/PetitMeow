#include "petit/exploration_vision.hpp"

#include <algorithm>
#include <array>
#include <cmath>
#include <cstdint>
#include <tuple>
#include <vector>

#include "petit/png_loader.hpp"

namespace petit {

namespace {

Image scale_tpl(const Image& src, double ui_scale, InterpMode mode) {
    if (src.empty() || std::abs(ui_scale - 1.0) < 0.02) return src;
    const int w = std::max(2, static_cast<int>(std::lround(src.width() * ui_scale)));
    const int h = std::max(2, static_cast<int>(std::lround(src.height() * ui_scale)));
    return resize(src.view(), w, h, mode);
}

Rect padded_rhythm_banner_roi(const ImageView& frame_bgr, const CoordMapper& mapper) {
    const Rect base = mapper.roi("rhythm_banner").clamped(frame_bgr.width(), frame_bgr.height());
    if (base.empty()) return base;
    const double s = std::max(0.25, mapper.scale());
    const int px = static_cast<int>(std::lround(52.0 * s));
    const int py = static_cast<int>(std::lround(24.0 * s));
    return Rect{base.x - px, base.y - py, base.w + 2 * px, base.h + 2 * py}
        .clamped(frame_bgr.width(), frame_bgr.height());
}

} // namespace

const char* rhythm_pose_to_string(RhythmPose pose) {
    switch (pose) {
    case RhythmPose::Idle: return "IDLE";
    case RhythmPose::A: return "A";
    case RhythmPose::W: return "W";
    case RhythmPose::D: return "D";
    }
    return "IDLE";
}

void RhythmDetector::set_banner_templates(const Image& listen_bgra, const Image& play_bgra) {
    listen_scale_ = 1.0;
    play_scale_ = 1.0;
    listen_bgr_ = listen_bgra.empty() ? Image{} : to_bgr24(listen_bgra.view());
    listen_alpha_ = listen_bgra.empty()
                        ? Image{}
                        : ((listen_bgra.channels() == 4)
                               ? extract_alpha_channel(listen_bgra.view())
                               : Image(listen_bgra.width(), listen_bgra.height(), 1, 255));
    play_bgr_ = play_bgra.empty() ? Image{} : to_bgr24(play_bgra.view());
    play_alpha_ = play_bgra.empty()
                      ? Image{}
                      : ((play_bgra.channels() == 4)
                             ? extract_alpha_channel(play_bgra.view())
                             : Image(play_bgra.width(), play_bgra.height(), 1, 255));
}

void RhythmDetector::add_host_template(RhythmPose pose, const Image& bgr) {
    if (bgr.empty()) return;
    bool has_primary = false;
    for (const auto& ht : host_templates_) {
        if (ht.pose == pose && ht.is_primary) {
            has_primary = true;
            break;
        }
    }
    host_templates_.push_back({pose, to_bgr24(bgr.view()), 1.0, !has_primary});
}

Result<bool> RhythmDetector::load_from_resolver(const ResourceResolver& resolver) {
    host_templates_.clear();
    int loaded = 0;

    Image lb, pb;
    if (auto p = resolver.resolve_image("rhythm/banner_listen.png"); p) {
        if (auto r = load_png_file(*p); r.ok()) { lb = std::move(r.value); ++loaded; }
    }
    if (auto p = resolver.resolve_image("rhythm/banner_play.png"); p) {
        if (auto r = load_png_file(*p); r.ok()) { pb = std::move(r.value); ++loaded; }
    }
    set_banner_templates(lb, pb);
    if (!lb.empty()) listen_scale_ = resolver.resolve_image_scale_factor("rhythm/banner_listen.png");
    if (!pb.empty()) play_scale_ = resolver.resolve_image_scale_factor("rhythm/banner_play.png");

    struct Spec { RhythmPose pose; const char* path; };
    constexpr Spec kHosts[] = {
        {RhythmPose::Idle, "rhythm/host_idle_1.png"},
        {RhythmPose::Idle, "rhythm/host_idle_2.png"},
        {RhythmPose::A, "rhythm/host_a.png"},
        {RhythmPose::A, "rhythm/host_a_on.png"},
        {RhythmPose::D, "rhythm/host_d.png"},
        {RhythmPose::D, "rhythm/host_d_on.png"},
        {RhythmPose::W, "rhythm/host_w.png"},
        {RhythmPose::W, "rhythm/host_w_in.png"},
        {RhythmPose::W, "rhythm/host_w_on.png"},
    };
    for (const auto& sp : kHosts) {
        if (auto p = resolver.resolve_image(sp.path); p) {
            if (auto r = load_png_file(*p); r.ok()) {
                add_host_template(sp.pose, r.value);
                if (!host_templates_.empty()) {
                    host_templates_.back().scale_factor = resolver.resolve_image_scale_factor(sp.path);
                }
                ++loaded;
            }
        }
    }
    if (loaded == 0) {
        return Result<bool>::failure("未加载到 rhythm/*.png 节拍模板");
    }
    return Result<bool>::success(true);
}

RhythmBanner RhythmDetector::detect_banner_fast(const ImageView& frame_bgr, const CoordMapper& mapper) {
    if (frame_bgr.empty() || frame_bgr.channels() < 3) return RhythmBanner::None;
    const Rect tight_roi = mapper.roi("rhythm_banner").clamped(frame_bgr.width(), frame_bgr.height());
    const Rect wide_roi = padded_rhythm_banner_roi(frame_bgr, mapper);
    if (wide_roi.empty()) return RhythmBanner::None;
    const double s2 = std::max(0.0625, mapper.scale() * mapper.scale());

    auto eval_roi = [&](const Rect& roi, double mult) -> RhythmBanner {
        if (roi.empty()) return RhythmBanner::None;
        int yellow = 0;
        int white = 0;
        for (int y = roi.y; y < roi.bottom(); ++y) {
            for (int x = roi.x; x < roi.right(); ++x) {
                const std::uint8_t* p = frame_bgr.ptr(x, y);
                const int b = p[0], g = p[1], r = p[2];
                if (r > 210 && g > 180 && b < 125) ++yellow;
                if (r > 220 && g > 220 && b > 220) ++white;
            }
        }
        if (yellow >= static_cast<int>(std::lround(280.0 * mult * s2))) return RhythmBanner::Play;
        if (white >= static_cast<int>(std::lround(350.0 * mult * s2))) return RhythmBanner::Listen;
        return RhythmBanner::None;
    };

    if (const RhythmBanner b = eval_roi(tight_roi, 1.0); b != RhythmBanner::None) return b;
    // 移动端不同屏幕比例下节拍横幅有 0.82x..1.20x 缩放与垂直微移，扩展窗口按 0.65x 面积门限兜底。
    return eval_roi(wide_roi, 0.65);
}

RhythmBanner RhythmDetector::detect_banner_confirmed(const ImageView& frame_bgr, const CoordMapper& mapper) const {
    if (frame_bgr.empty() || frame_bgr.channels() < 3) return RhythmBanner::None;
    // PR #1938：移除绝对 RGB>220 的 detect_banner_fast 前置早退，避免 HDR/夜间调光/OEM 压暗导致首轮 LISTEN 漏检；
    // 仅在未加载任何横幅模板时回退快速色域检测，模板就绪时直接走双横幅掩码 NCC。
    if (play_bgr_.empty() && listen_bgr_.empty()) {
        return detect_banner_fast(frame_bgr, mapper);
    }
    const double s = std::max(0.25, mapper.scale());
    const Rect roi = padded_rhythm_banner_roi(frame_bgr, mapper);
    if (roi.empty()) return RhythmBanner::None;
    const Image crop = to_bgr24(frame_bgr.subview(roi));

    static constexpr std::array<double, 5> kScaleMults = {1.0, 1.12, 0.88, 1.20, 0.82};
    auto best_tpl_score = [&](const Image& tpl_bgr, const Image& tpl_alpha, double tpl_sc) -> double {
        if (tpl_bgr.empty()) return -1.0;
        double best = -1.0;
        for (double mult : kScaleMults) {
            const double eff = s * tpl_sc * mult;
            const Image tpl = scale_tpl(tpl_bgr, eff, eff > 1.0 ? InterpMode::Bilinear : InterpMode::Area);
            const Image msk = scale_tpl(tpl_alpha, eff, InterpMode::Nearest);
            if (tpl.width() > crop.width() || tpl.height() > crop.height()) continue;
            const MatchResult mr = match_template_best(crop.view(), tpl.view(), MatchMethod::CCoeffNormed, msk.view());
            if (mr.valid && mr.score > best) {
                best = mr.score;
            }
        }
        return best;
    };

    const double listen_score = best_tpl_score(listen_bgr_, listen_alpha_, listen_scale_);
    const double play_score = best_tpl_score(play_bgr_, play_alpha_, play_scale_);
    if (listen_score < kBannerMatchThreshold && play_score < kBannerMatchThreshold) {
        return RhythmBanner::None;
    }
    return (play_score > listen_score) ? RhythmBanner::Play : RhythmBanner::Listen;
}

RhythmPoseResult RhythmDetector::match_host_pose(const ImageView& frame_bgr, const CoordMapper& mapper) const {
    RhythmPoseResult res{};
    if (host_templates_.empty() || frame_bgr.empty() || frame_bgr.channels() < 3) return res;
    const Rect tight_roi = mapper.roi("rhythm_host").clamped(frame_bgr.width(), frame_bgr.height());
    if (tight_roi.empty()) return res;
    const double s = std::max(0.25, mapper.scale());
    const Image tight_crop = to_bgr24(frame_bgr.subview(tight_roi));

    const int pad_px = static_cast<int>(std::lround(16.0 * s));
    const Rect wide_roi = Rect{tight_roi.x - pad_px, tight_roi.y - pad_px,
                               tight_roi.w + 2 * pad_px, tight_roi.h + 2 * pad_px}
                              .clamped(frame_bgr.width(), frame_bgr.height());
    const Image wide_crop = to_bgr24(frame_bgr.subview(wide_roi));

    // 按姿态聚合同类最高分：先跑精确原框匹配（保持 1280x720 / 1920x1080 原生单测零偏差），低于 0.85 时在扩展窗口做 3 尺度滑窗搜索适配手机端视角微偏。
    double best_by_pose[4] = {-1.0, -1.0, -1.0, -1.0};
    double primary_by_pose[4] = {-1.0, -1.0, -1.0, -1.0};
    static constexpr std::array<double, 3> kHostScales = {1.0, 1.12, 0.88};
    for (const auto& ht : host_templates_) {
        const Image patch = (tight_crop.width() == ht.bgr.width() && tight_crop.height() == ht.bgr.height())
                                ? tight_crop
                                : resize(tight_crop.view(), ht.bgr.width(), ht.bgr.height(),
                                         tight_crop.width() < ht.bgr.width() ? InterpMode::Bilinear : InterpMode::Area);
        double sc = match_patch_score(patch.view(), ht.bgr.view(), MatchMethod::CCoeffNormed);
        if (sc < 0.85 && !wide_crop.empty()) {
            for (double mult : kHostScales) {
                const double eff = s * ht.scale_factor * mult;
                const Image stpl = scale_tpl(ht.bgr, eff, eff > 1.0 ? InterpMode::Bilinear : InterpMode::Area);
                if (stpl.width() <= wide_crop.width() && stpl.height() <= wide_crop.height()) {
                    const MatchResult mr = match_template_best(wide_crop.view(), stpl.view(), MatchMethod::CCoeffNormed);
                    if (mr.valid) sc = std::max(sc, mr.score);
                }
            }
        }
        const auto idx = static_cast<std::size_t>(ht.pose);
        best_by_pose[idx] = std::max(best_by_pose[idx], sc);
        if (ht.is_primary) {
            primary_by_pose[idx] = sc;
        }
    }

    int best_idx = 0;
    double best_sc = best_by_pose[0];
    double second_sc = -1.0;
    for (int i = 1; i < 4; ++i) {
        if (best_by_pose[i] > best_sc) {
            second_sc = best_sc;
            best_sc = best_by_pose[i];
            best_idx = i;
        } else if (best_by_pose[i] > second_sc) {
            second_sc = best_by_pose[i];
        }
    }
    res.score = std::max(0.0, best_sc);
    res.second_score = std::max(0.0, second_sc);
    res.pose = (best_sc >= kHostMinConfidence) ? static_cast<RhythmPose>(best_idx) : RhythmPose::Idle;
    const auto p_idx = static_cast<std::size_t>(res.pose);
    res.primary_score = (primary_by_pose[p_idx] >= 0.0) ? primary_by_pose[p_idx] : res.score;
    return res;
}

double RhythmDetector::compute_pose_motion(const ImageView& cur_gray,
                                           const std::vector<std::pair<double, Image>>& history,
                                           double now_s) {
    return compute_pose_motion_metrics(cur_gray, history, now_s).mean;
}

RhythmMotionMetrics RhythmDetector::compute_pose_motion_metrics(
    const ImageView& cur_gray,
    const std::vector<std::pair<double, Image>>& history,
    double now_s) {
    RhythmMotionMetrics out{};
    if (cur_gray.empty() || history.empty()) return out;

    // 重复帧（画面卡顿）检测：与最近一帧灰度 absdiff 均值 < kDuplicateFrameDiffMax。
    const auto& last_img = history.back().second;
    if (last_img.width() == cur_gray.width() && last_img.height() == cur_gray.height()) {
        const double prev_diff = mean_absdiff_gray(cur_gray, last_img.view());
        out.is_duplicate = (prev_diff < kDuplicateFrameDiffMax);
    }

    constexpr double kTargetDt = 1.0 / 30.0; // 33.3ms
    const Image* best_ref = nullptr;
    double best_err = 1e9;
    double best_dt = kTargetDt;
    for (const auto& [ts, img] : history) {
        const double dt = now_s - ts;
        if (dt < 0.022 || dt > 0.095) continue;
        const double err = std::abs(dt - kTargetDt);
        if (err < best_err) {
            best_err = err;
            best_ref = &img;
            best_dt = dt;
        }
    }
    if (!best_ref || best_ref->width() != cur_gray.width() || best_ref->height() != cur_gray.height()) {
        return out;
    }

    // 统计灰度绝对差直方图，一次扫描计算均值与 p90 局部运动量（O(W*H)）。
    std::array<int, 256> hist{};
    std::uint64_t sum = 0;
    const int w = cur_gray.width();
    const int h = cur_gray.height();
    const int n_px = w * h;
    if (n_px <= 0) return out;
    for (int y = 0; y < h; ++y) {
        const std::uint8_t* a = cur_gray.row(y);
        const std::uint8_t* b = best_ref->row(y);
        for (int x = 0; x < w; ++x) {
            const int d = std::abs(static_cast<int>(a[x]) - static_cast<int>(b[x]));
            ++hist[static_cast<std::size_t>(d)];
            sum += static_cast<std::uint64_t>(d);
        }
    }
    double mean_raw = static_cast<double>(sum) / static_cast<double>(n_px);
    const double pos = 0.90 * static_cast<double>(n_px - 1);
    const int lo_idx = static_cast<int>(pos);
    const int hi_idx = std::min(n_px - 1, lo_idx + 1);
    int cum = 0;
    int v_lo = 0;
    int v_hi = 0;
    bool got_lo = false;
    for (int v = 0; v < 256; ++v) {
        cum += hist[static_cast<std::size_t>(v)];
        if (!got_lo && cum > lo_idx) {
            v_lo = v;
            got_lo = true;
        }
        if (cum > hi_idx) {
            v_hi = v;
            break;
        }
    }
    double p90_raw = static_cast<double>(v_lo) + (pos - static_cast<double>(lo_idx)) * static_cast<double>(v_hi - v_lo);
    if (best_dt > 0.055) {
        const double scale = 0.055 / best_dt;
        mean_raw *= scale;
        p90_raw *= scale;
    }
    out.mean = mean_raw;
    out.local_p90 = p90_raw;
    out.valid = true;
    return out;
}

namespace {

struct RetrigProfile {
    double t_play = 0.0;
    bool use_local = false;
    double med_dt = 0.033;
    double idle_guard_win = 0.078;
    double rebound_win = 0.28;
    double min_retrig_gap = 0.12;
    double snap_thr = 13.0;
    double snap_prom_thr = 5.2;
    double soft_dip_thr = 0.10;
    double soft_recovery_thr = 0.095;
    double soft_max_score_thr = 0.86;
    double strong_onset_thr = 13.0;
};

struct RetrigOutcome {
    double event_t = 0.0;
    double peak_mot = 0.0;
    double rebound_peak_t = 0.0;
    double confidence = 0.0;
};

double sample_primary_score(const RhythmSample& s) {
    return (s.primary_score >= 0.0) ? s.primary_score : s.score;
}

double sample_motion(const RhythmSample& s, bool use_local) {
    return (use_local && s.local_motion >= 0.0) ? s.local_motion : s.motion;
}

// #776：同键连击因果回弹校验（支持快歌尾部前瞻、深谷 3 帧回升与重复帧过滤）。
std::optional<RetrigOutcome> evaluate_retrigger(
    const std::vector<RhythmSample>& tail_samples,
    std::size_t start_idx,
    RhythmPose pose,
    const RhythmSample& sample,
    double p_score,
    double mot,
    double valley_motion,
    double pre_peak,
    double pre_trough,
    double pre_trough_t,
    bool has_recent_trough,
    double cur_trough_score,
    bool hard_motion_hit,
    bool soft_dip_hit,
    double last_note_t,
    bool has_notes,
    const RetrigProfile& cfg) {
    bool has_near = false;
    for (std::size_t m = start_idx + 1; m < tail_samples.size(); ++m) {
        const auto& fs = tail_samples[m];
        if (fs.t_s <= sample.t_s) continue;
        if (fs.t_s > sample.t_s + cfg.idle_guard_win) break;
        has_near = true;
        if (fs.pose == RhythmPose::Idle) return std::nullopt;
    }
    if (!has_near) return std::nullopt;

    std::vector<const RhythmSample*> same_future;
    for (std::size_t m = start_idx + 1; m < tail_samples.size(); ++m) {
        const auto& wm = tail_samples[m];
        if (wm.t_s <= sample.t_s) continue;
        if (wm.t_s > sample.t_s + cfg.rebound_win) break;
        if (wm.pose != pose) break;
        if (!wm.is_duplicate) {
            same_future.push_back(&wm);
        }
    }
    if (same_future.empty()) return std::nullopt;

    double trough_score = cur_trough_score;
    double trough_t = (has_recent_trough && pre_trough < p_score) ? pre_trough_t : sample.t_s;
    double best_recovery_gain = std::max(0.0, p_score - trough_score);
    double rebound_peak_t = sample.t_s;
    double max_mot = mot;
    std::vector<std::pair<double, double>> fall_samples{{sample.t_s, mot}};
    std::vector<std::pair<double, double>> rise_samples;
    if (trough_t <= sample.t_s) {
        rise_samples.emplace_back(sample.t_s, mot);
    }
    int rising_after_trough = 0;
    double prev_after = trough_score;

    for (const RhythmSample* fsp : same_future) {
        const auto& fs = *fsp;
        const double fs_p = sample_primary_score(fs);
        const double fs_mot = sample_motion(fs, cfg.use_local);
        if (fs_p < trough_score - 0.002) {
            if (fs.t_s <= sample.t_s + cfg.idle_guard_win) {
                trough_score = fs_p;
                trough_t = fs.t_s;
                best_recovery_gain = 0.0;
                rebound_peak_t = fs.t_s;
                if (fs.motion_valid) {
                    fall_samples.emplace_back(fs.t_s, fs_mot);
                }
                rise_samples.clear();
                rising_after_trough = 0;
                prev_after = trough_score;
            } else {
                break;
            }
        } else {
            if (fs_p > prev_after) {
                ++rising_after_trough;
            }
            prev_after = fs_p;
            if (fs.motion_valid) {
                rise_samples.emplace_back(fs.t_s, fs_mot);
            }
            const double gain = fs_p - trough_score;
            if (gain > best_recovery_gain) {
                best_recovery_gain = gain;
                rebound_peak_t = fs.t_s;
            }
            if (fs.motion_valid && fs_p >= p_score) {
                max_mot = std::max(max_mot, fs_mot);
            }
        }
    }

    const double max_same_score = std::max(p_score, trough_score + best_recovery_gain);
    const double dip_from_peak = std::max(0.0, pre_peak - trough_score);

    auto max_pair = [](const std::vector<std::pair<double, double>>& v, double def_t, double def_m) {
        if (v.empty()) return std::pair<double, double>{def_t, def_m};
        auto best = v.front();
        for (const auto& p : v) {
            if (p.second > best.second) best = p;
        }
        return best;
    };

    std::vector<std::pair<double, double>> rise_win;
    for (const auto& p : rise_samples) {
        if (p.first <= rebound_peak_t + 0.01) rise_win.push_back(p);
    }
    const auto [fall_t, fall_m] = max_pair(fall_samples, sample.t_s, mot);
    const auto [rise_t, rise_m] = max_pair(rise_win, trough_t, 0.0);
    const bool early_decay = soft_dip_hit && (trough_t - sample.t_s) > 0.045;
    const bool end_of_bar = (cfg.t_play - sample.t_s) <= 0.26;

    bool rebounded = false;
    bool strong_snap = false;
    if (hard_motion_hit) {
        const double first_sf_p = sample_primary_score(*same_future.front());
        rebounded = (dip_from_peak >= 0.075 && best_recovery_gain >= 0.055) ||
                    (dip_from_peak >= 0.105 && best_recovery_gain >= 0.042 && rising_after_trough >= 3);
        if (!rebounded && end_of_bar && cfg.use_local) {
            rebounded = (std::max(fall_m, rise_m) >= cfg.strong_onset_thr &&
                         dip_from_peak >= 0.14 &&
                         best_recovery_gain >= 0.035 &&
                         rising_after_trough >= 2);
        }
        strong_snap = (pre_peak >= 0.85 &&
                       dip_from_peak >= 0.02 &&
                       max_mot >= cfg.snap_thr &&
                       (max_mot - valley_motion) >= cfg.snap_prom_thr &&
                       max_same_score >= 0.78 &&
                       (best_recovery_gain >= 0.035 || max_same_score >= (p_score + 0.02)) &&
                       first_sf_p >= (p_score - 0.015));
    } else {
        rebounded = (!early_decay &&
                     dip_from_peak >= cfg.soft_dip_thr &&
                     best_recovery_gain >= cfg.soft_recovery_thr &&
                     max_same_score >= cfg.soft_max_score_thr);
    }

    const bool enough_evidence = (same_future.size() >= 2) ||
                                 (cfg.med_dt >= RhythmDetector::kLowFpsMedDtS && (rebounded || strong_snap));
    if (!(enough_evidence && (rebounded || strong_snap))) {
        return std::nullopt;
    }

    double event_t = sample.t_s;
    if (rebounded && cfg.use_local) {
        if (rise_m > fall_m * 0.92 && rise_m >= 24.0) {
            const double thr = std::max(24.0, rise_m * 0.78);
            event_t = rise_t;
            for (const auto& [t_, m_] : rise_win) {
                if (m_ >= thr) { event_t = t_; break; }
            }
        } else if (fall_m >= 25.0 && trough_t > sample.t_s) {
            const double thr = std::max(25.0, fall_m * 0.85);
            event_t = fall_t;
            for (const auto& [t_, m_] : fall_samples) {
                if (m_ >= thr) { event_t = t_; break; }
            }
        } else {
            event_t = std::max(sample.t_s, trough_t);
        }
    } else if (rebounded) {
        event_t = std::max(sample.t_s, trough_t);
    }

    if (has_notes && (event_t - last_note_t) < cfg.min_retrig_gap) {
        return std::nullopt;
    }
    return RetrigOutcome{event_t, std::max({max_mot, fall_m, rise_m}), rebound_peak_t, max_same_score};
}

} // namespace

std::pair<double, double> RhythmDetector::listen_parse_window(double t_listen, double t_play) {
    const double bar = std::max(0.8, t_play - t_listen);
    return {t_listen + std::min(0.11, bar * 0.050), t_play - std::min(0.05, bar * 0.025)};
}

std::vector<RhythmNote> RhythmDetector::parse_listen_notes(const std::vector<RhythmSample>& samples,
                                                           double t_listen,
                                                           double t_play) {
    std::vector<RhythmNote> notes;
    const double bar = t_play - t_listen;
    if (samples.empty() || bar <= 0.20) return notes;

    const auto [win_start, win_end] = listen_parse_window(t_listen, t_play);
    const double pose_gap = std::clamp(bar * 0.065, 0.085, 0.140);
    const double min_retrig_gap = std::clamp(bar * 0.070, 0.100, 0.155);
    const double confirm_win = std::clamp(bar * 0.052, 0.068, 0.115);
    const double rebound_win = std::max(confirm_win, std::min(0.30, bar * 0.14));
    const double idle_guard_win = std::min(confirm_win, 0.078);

    // #776：tail_samples 保留至 t_play 供小节尾部同键连击回弹前瞻，window 截断至 win_end。
    std::vector<RhythmSample> tail_samples;
    std::size_t window_len = 0;
    for (const auto& s : samples) {
        if (s.t_s < win_start || s.t_s > t_play) continue;
        tail_samples.push_back(s);
        if (s.t_s <= win_end) {
            window_len = tail_samples.size();
        }
    }
    if (window_len < 2) return notes;

    bool use_local = false;
    for (std::size_t k = 0; k < window_len; ++k) {
        if (tail_samples[k].local_motion >= 0.0) {
            use_local = true;
            break;
        }
    }

    const double arm_thr = use_local ? 23.0 : 7.8;
    const double spike_thr = use_local ? 25.0 : 10.5;
    const double prom_thr = use_local ? 7.0 : 3.2;
    const double soft_thr = use_local ? 23.0 : 8.5;
    const double soft_prom_thr = use_local ? 5.5 : 2.8;
    const double snap_thr = use_local ? 38.0 : 13.0;
    const double snap_prom_thr = use_local ? 15.0 : 5.2;
    const double adaptive_onset = use_local ? 38.0 : 11.0;
    const double adaptive_cap = use_local ? 29.0 : 10.2;
    const double soft_dip_thr = use_local ? 0.08 : 0.10;
    const double soft_recovery_thr = use_local ? 0.08 : 0.095;
    const double soft_max_score_thr = use_local ? 0.91 : 0.86;
    const double strong_onset_thr = use_local ? 34.0 : 13.0;

    std::vector<double> dts;
    for (std::size_t k = 1; k < window_len; ++k) {
        const double dt = tail_samples[k].t_s - tail_samples[k - 1].t_s;
        if (dt >= 0.004 && dt <= 0.20) dts.push_back(dt);
    }
    const double med_dt = dts.empty() ? 0.033 : median(std::move(dts));
    const bool low_fps = (med_dt >= kLowFpsMedDtS);

    const RetrigProfile retrig_cfg{
        t_play, use_local, med_dt, idle_guard_win, rebound_win, min_retrig_gap,
        snap_thr, snap_prom_thr, soft_dip_thr, soft_recovery_thr, soft_max_score_thr, strong_onset_thr,
    };

    RhythmPose active_pose = RhythmPose::Idle;
    double last_note_t = -1e9;
    bool motion_armed = false;
    double valley_motion = 999.0;
    double onset_peak_motion = 0.0;
    double active_peak_score = 0.0;
    double recent_trough_score = 1.0;
    double recent_trough_t = -1e9;
    double retrig_settle_t = -1e9;

    for (std::size_t j = 0; j < window_len; ++j) {
        const auto& s = tail_samples[j];
        const RhythmPose pose = s.pose;
        const double p_score = sample_primary_score(s);
        const double mot = sample_motion(s, use_local);

        if (pose == RhythmPose::Idle) {
            active_pose = RhythmPose::Idle;
            motion_armed = false;
            valley_motion = 999.0;
            onset_peak_motion = 0.0;
            continue;
        }

        // 1) 切姿音符 (POSE)
        if (pose != active_pose && (s.t_s - last_note_t) >= pose_gap) {
            const bool next_same = (j + 1 < window_len && tail_samples[j + 1].pose == pose);
            const bool single_ok = low_fps &&
                                   ((s.score >= 0.72 && s.margin >= 0.09) || s.score >= 0.80);
            if (next_same || single_ok) {
                notes.push_back({s.t_s - t_listen, pose, false, s.score});
                active_pose = pose;
                last_note_t = s.t_s;
                motion_armed = false;
                valley_motion = 999.0;
                onset_peak_motion = mot;
                active_peak_score = p_score;
                recent_trough_score = 1.0;
                recent_trough_t = -1e9;
                retrig_settle_t = -1e9;
                continue;
            }
        }

        // 2) 同键连击 (RETRIG)
        if (pose == active_pose) {
            const double dt_since_note = s.t_s - last_note_t;
            const double pre_peak = active_peak_score;
            const double pre_trough = recent_trough_score;
            const double pre_trough_t = recent_trough_t;
            if (s.is_duplicate) continue;

            const bool settling = (dt_since_note < 0.045 || s.t_s < retrig_settle_t);
            if (settling && s.motion_valid) {
                onset_peak_motion = std::max(onset_peak_motion, mot);
            } else if (s.motion_valid) {
                valley_motion = std::min(valley_motion, mot);
                const double adaptive_arm = std::max(arm_thr, onset_peak_motion * 0.60);
                if (!motion_armed &&
                    (mot < arm_thr ||
                     (onset_peak_motion >= adaptive_onset && mot <= adaptive_arm && mot <= adaptive_cap))) {
                    motion_armed = true;
                }

                const bool has_recent_trough = (s.t_s - pre_trough_t) <= 0.16;
                const double cur_trough_score = has_recent_trough ? std::min(p_score, pre_trough) : p_score;
                const double cur_dip = std::max(0.0, pre_peak - cur_trough_score);
                const bool hard_motion_hit = (mot >= spike_thr && (mot - valley_motion) >= prom_thr);
                const bool soft_dip_hit = (!hard_motion_hit &&
                                           mot >= soft_thr &&
                                           (mot - valley_motion) >= soft_prom_thr &&
                                           pre_peak >= 0.84 &&
                                           cur_dip >= soft_dip_thr);

                if (motion_armed && (hard_motion_hit || soft_dip_hit) && dt_since_note >= min_retrig_gap) {
                    if (auto retrig = evaluate_retrigger(
                            tail_samples, j, pose, s, p_score, mot, valley_motion,
                            pre_peak, pre_trough, pre_trough_t, has_recent_trough,
                            cur_trough_score, hard_motion_hit, soft_dip_hit,
                            last_note_t, !notes.empty(), retrig_cfg);
                        retrig.has_value()) {
                        notes.push_back({retrig->event_t - t_listen, pose, true, retrig->confidence});
                        last_note_t = retrig->event_t;
                        motion_armed = false;
                        valley_motion = 999.0;
                        onset_peak_motion = retrig->peak_mot;
                        active_peak_score = p_score;
                        recent_trough_score = p_score;
                        recent_trough_t = s.t_s;
                        retrig_settle_t = std::max(s.t_s, retrig->rebound_peak_t - 0.04);
                        continue;
                    }
                }
            }

            if (p_score > active_peak_score) {
                active_peak_score = p_score;
                recent_trough_score = p_score;
                recent_trough_t = s.t_s;
            } else if (dt_since_note >= 0.045 &&
                       ((s.t_s - recent_trough_t) > 0.18 || p_score < recent_trough_score)) {
                recent_trough_score = p_score;
                recent_trough_t = s.t_s;
            }
        }
    }
    return notes;
}

std::pair<std::vector<RhythmNote>, double> RhythmDetector::calibrate_initial_listen_notes(
    const std::vector<RhythmNote>& notes,
    double bar_dur) {
    if (bar_dur < kInitialBarCalibMinS || notes.size() < 2) {
        return {notes, bar_dur};
    }

    const double first_off_ratio = notes.front().offset_s / bar_dur;
    if (first_off_ratio < 0.08 || first_off_ratio > 0.24) {
        return {notes, bar_dur};
    }

    auto grid_residuals = [&](double bar_sec, double delta, int subdiv) {
        const double step = bar_sec / static_cast<double>(subdiv);
        double sum_err = 0.0;
        double max_err = 0.0;
        int first_slot = 0;
        for (std::size_t idx = 0; idx < notes.size(); ++idx) {
            const double t = notes[idx].offset_s + delta - kInitialBarCalibOnsetLagS;
            const int slot = static_cast<int>(std::lround(t / step));
            const double err = std::abs(t - static_cast<double>(slot) * step);
            if (idx == 0) first_slot = slot;
            sum_err += err;
            max_err = std::max(max_err, err);
        }
        return std::tuple<double, double, int, double>{
            sum_err / static_cast<double>(notes.size()), max_err, first_slot, step};
    };

    const auto [mean0, _mx0, _s0, _st0] = grid_residuals(bar_dur, 0.0, 8);
    const auto [mean0_16, _mx016, _s016, _st016] = grid_residuals(bar_dur, 0.0, 16);

    const double base_bar1 = bar_dur * (8.0 / 7.0);
    bool has_best = false;
    double best_obj = 1e9;
    double best_bar_est = bar_dur;
    double best_delta = 0.0;
    double best_mean1 = 0.0;
    double best_max1 = 0.0;
    int best_first_slot = 0;
    double best_step1 = 0.0;

    for (int i = -10; i <= 30; ++i) {
        const double bar_est = base_bar1 + static_cast<double>(i) * 0.005;
        const double delta = bar_est - bar_dur;
        if (delta <= 0.0 || bar_est > kInitialBarCalibMaxEstS) continue;
        const auto [m1, mx1, slot0, step1] = grid_residuals(bar_est, delta, 8);
        const double obj = m1 + 0.35 * mx1 + 0.15 * std::abs(bar_est - base_bar1);
        if (!has_best || obj < best_obj) {
            has_best = true;
            best_obj = obj;
            best_bar_est = bar_est;
            best_delta = delta;
            best_mean1 = m1;
            best_max1 = mx1;
            best_first_slot = slot0;
            best_step1 = step1;
        }
    }

    if (!has_best) return {notes, bar_dur};

    const bool accept = (best_first_slot >= 2 &&
                         best_mean1 <= std::min(0.035, best_step1 * 0.10) &&
                         best_max1 <= std::min(0.052, best_step1 * 0.15) &&
                         best_mean1 + 0.025 < mean0 &&
                         best_mean1 < mean0 * 0.50 &&
                         best_mean1 < mean0_16);
    if (!accept) return {notes, bar_dur};

    std::vector<RhythmNote> calibrated = notes;
    for (auto& n : calibrated) {
        n.offset_s += best_delta;
    }
    return {std::move(calibrated), best_bar_est};
}

} // namespace petit
