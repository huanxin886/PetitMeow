#include "orchard_internal.hpp"

#include <algorithm>
#include <cmath>
#include <cstddef>
#include <cstdint>
#include <cstdio>
#include <ctime>
#include <filesystem>
#include <limits>
#include <string>
#include <string_view>
#include <utility>
#include <vector>

#include "../../task_internal.hpp"
#include "../woodcut_session_ops.hpp"
#include "petit/account_uid_reader.hpp"
#include "petit/common/math/stats.hpp"
#include "petit/common/text/ascii_str.hpp"
#include "petit/common/vision/motion_observability.hpp"
#include "petit/harvest_toast_ocr.hpp"
#include "petit/virtual_joystick.hpp"
#include "petit/woodcutting_tuning_profile.hpp"

namespace petit::nav {
namespace {

std::string format_utc8_day_key(std::int64_t epoch_sec) {
    // 每日 04:00 UTC+8 刷新（对齐上游游戏日常刷新口径）。
    constexpr std::int64_t kUtc8Sec = 8 * 3600;
    constexpr std::int64_t kResetOffsetSec = 4 * 3600;
    const std::time_t shifted = static_cast<std::time_t>(epoch_sec + kUtc8Sec - kResetOffsetSec);
    std::tm tm_val{};
#ifdef _WIN32
    gmtime_s(&tm_val, &shifted);
#else
    gmtime_r(&shifted, &tm_val);
#endif
    char buf[16]{};
    std::snprintf(buf,
                  sizeof(buf),
                  "%04d-%02d-%02d",
                  tm_val.tm_year + 1900,
                  tm_val.tm_mon + 1,
                  tm_val.tm_mday);
    return std::string(buf);
}

} // namespace

// ---------------------------------------------------------------------------
// Camera Visibility & SceneTrack (#568)
// ---------------------------------------------------------------------------

double orchard_visible_score(const ImageView& frame_bgr) {
    if (frame_bgr.empty() || frame_bgr.channels() < 3) return 0.0;
    const auto& ocfg = active_orchard_profile();
    const double sx = static_cast<double>(frame_bgr.width()) / static_cast<double>(kOrchardNormW);
    const double sy = static_cast<double>(frame_bgr.height()) / static_cast<double>(kOrchardNormH);
    const int x0 = std::clamp(static_cast<int>(std::lround(585.0 * sx)), 0, frame_bgr.width() - 1);
    const int x1 = std::clamp(static_cast<int>(std::lround(695.0 * sx)), x0 + 1, frame_bgr.width());
    const int y0 = std::clamp(static_cast<int>(std::lround(322.0 * sy)), 0, frame_bgr.height() - 1);
    const int y1 = std::clamp(static_cast<int>(std::lround(470.0 * sy)), y0 + 1, frame_bgr.height());

    int total = 0;
    int foliage = 0;
    for (int y = y0; y < y1; ++y) {
        const std::uint8_t* row = frame_bgr.row(y);
        for (int x = x0; x < x1; ++x) {
            const std::uint8_t* px = row + x * frame_bgr.channels();
            const double b = px[0] / 255.0;
            const double g = px[1] / 255.0;
            const double r = px[2] / 255.0;
            const double cmax = std::max({r, g, b});
            const double cmin = std::min({r, g, b});
            const double delta = cmax - cmin;
            const double s = (cmax > 1e-6) ? (delta / cmax) : 0.0;
            double h_deg = 0.0;
            if (delta > 1e-6) {
                if (cmax == r) h_deg = 60.0 * std::fmod(((g - b) / delta), 6.0);
                else if (cmax == g) h_deg = 60.0 * (((b - r) / delta) + 2.0);
                else h_deg = 60.0 * (((r - g) / delta) + 4.0);
                if (h_deg < 0.0) h_deg += 360.0;
            }
            if (h_deg >= ocfg.visible_hsv_hue_min && h_deg <= ocfg.visible_hsv_hue_max &&
                s >= ocfg.visible_hsv_sat_min && cmax >= ocfg.visible_hsv_val_min) {
                ++foliage;
            }
            ++total;
        }
    }
    return (total > 0) ? (static_cast<double>(foliage) / static_cast<double>(total)) : 0.0;
}

bool orchard_map_notice_visible(const ImageView& frame_bgr) {
    if (frame_bgr.empty() || frame_bgr.channels() < 3) return false;
    Image resized;
    ImageView view = frame_bgr;
    if (view.width() != kOrchardNormW || view.height() != kOrchardNormH) {
        resized = resize(view, kOrchardNormW, kOrchardNormH, InterpMode::Bilinear);
        view = resized.view();
    }
    const auto& ocfg = active_orchard_profile();
    // PR #1131：默认 ROI [840, 108, 332, 172]，检测浅色通知横幅连通域；热更 ROI 仍二次夹紧防越界。
    const int rx0 = std::clamp(ocfg.map_notice_roi_720.x, 0, kOrchardNormW - 1);
    const int ry0 = std::clamp(ocfg.map_notice_roi_720.y, 0, kOrchardNormH - 1);
    const int rw = std::clamp(ocfg.map_notice_roi_720.w, 1, kOrchardNormW - rx0);
    const int rh = std::clamp(ocfg.map_notice_roi_720.h, 1, kOrchardNormH - ry0);
    const int right_reach_min = std::max(1, rw - 24);
    std::vector<std::uint8_t> mask(static_cast<std::size_t>(rw) * static_cast<std::size_t>(rh), 0);
    for (int y = 0; y < rh; ++y) {
        const std::uint8_t* row = view.row(ry0 + y);
        for (int x = 0; x < rw; ++x) {
            const std::uint8_t* px = row + static_cast<std::size_t>(rx0 + x) * 3u;
            if (px[0] >= 185 && px[1] >= 190 && px[2] >= 190) {
                mask[static_cast<std::size_t>(y) * static_cast<std::size_t>(rw) + static_cast<std::size_t>(x)] = 1;
            }
        }
    }
    std::vector<std::uint8_t> vis(mask.size(), 0);
    std::vector<int> qx;
    std::vector<int> qy;
    qx.reserve(4096);
    qy.reserve(4096);
    for (int y = 0; y < rh; ++y) {
        for (int x = 0; x < rw; ++x) {
            const std::size_t idx = static_cast<std::size_t>(y) * static_cast<std::size_t>(rw) + static_cast<std::size_t>(x);
            if (!mask[idx] || vis[idx]) continue;
            vis[idx] = 1;
            qx.clear();
            qy.clear();
            qx.push_back(x);
            qy.push_back(y);
            int min_x = x, max_x = x, min_y = y, max_y = y;
            int area = 0;
            for (std::size_t head = 0; head < qx.size(); ++head) {
                const int cx = qx[head];
                const int cy = qy[head];
                ++area;
                if (cx < min_x) min_x = cx;
                if (cx > max_x) max_x = cx;
                if (cy < min_y) min_y = cy;
                if (cy > max_y) max_y = cy;
                for (int dy = -1; dy <= 1; ++dy) {
                    const int ny = cy + dy;
                    if (ny < 0 || ny >= rh) continue;
                    for (int dx = -1; dx <= 1; ++dx) {
                        if (dx == 0 && dy == 0) continue;
                        const int nx = cx + dx;
                        if (nx < 0 || nx >= rw) continue;
                        const std::size_t nidx = static_cast<std::size_t>(ny) * static_cast<std::size_t>(rw) + static_cast<std::size_t>(nx);
                        if (mask[nidx] && !vis[nidx]) {
                            vis[nidx] = 1;
                            qx.push_back(nx);
                            qy.push_back(ny);
                        }
                    }
                }
            }
            const int bw = max_x - min_x + 1;
            const int bh = max_y - min_y + 1;
            if (min_x >= 12 && min_x <= 78 && min_y >= 12 && min_y <= 68 &&
                min_x + bw >= right_reach_min && bh >= 48 && bh <= 122 &&
                area >= ocfg.map_notice_min_area) {
                return true;
            }
        }
    }
    return false;
}

bool orchard_repeats_path(const std::vector<OrchardPoint>& landings) noexcept {
    constexpr double kTol = static_cast<double>(kOrchardStep) * 0.5;
    for (const std::size_t period : {std::size_t{2}, std::size_t{3}}) {
        const std::size_t need = 2 * period + 1;
        if (landings.size() < need) continue;
        const std::size_t base = landings.size() - need;
        if (landings[base].dist(landings.back()) > kTol) continue;
        bool moved = false;
        for (std::size_t i = 1; i < period; ++i) {
            if (landings[base + i].dist(landings[base]) > kTol) {
                moved = true;
                break;
            }
        }
        if (!moved) continue;
        bool all_match = true;
        for (std::size_t i = 0; i <= period; ++i) {
            if (landings[base + i].dist(landings[base + i + period]) > kTol) {
                all_match = false;
                break;
            }
        }
        if (all_match) return true;
    }
    return false;
}

bool orchard_has_orange_center(const ImageView& frame_bgr, int cx, int cy) noexcept {
    if (frame_bgr.empty() || frame_bgr.channels() < 3) return false;
    const int w = frame_bgr.width();
    const int h = frame_bgr.height();
    if (cx < 0 || cx >= w || cy < 0 || cy >= h) return false;
    double sum_b = 0.0, sum_g = 0.0, sum_r = 0.0;
    int cnt = 0;
    for (int dy = -1; dy <= 1; ++dy) {
        const int y = std::clamp(cy + dy, 0, h - 1);
        const std::uint8_t* row = frame_bgr.row(y);
        for (int dx = -1; dx <= 1; ++dx) {
            const int x = std::clamp(cx + dx, 0, w - 1);
            const std::uint8_t* px = row + static_cast<std::size_t>(x) * static_cast<std::size_t>(frame_bgr.channels());
            sum_b += static_cast<double>(px[0]);
            sum_g += static_cast<double>(px[1]);
            sum_r += static_cast<double>(px[2]);
            ++cnt;
        }
    }
    if (cnt <= 0) return false;
    const auto& ocfg = active_orchard_profile();
    const double mb = sum_b / cnt;
    const double mg = sum_g / cnt;
    const double mr = sum_r / cnt;
    return (mr - mb >= ocfg.orange_r_minus_b_min) && (mr >= ocfg.orange_r_over_g_min * mg);
}

std::vector<Rect> orchard_outlined_nameplates(const ImageView& frame_bgr) {
    std::vector<Rect> out;
    if (frame_bgr.empty() || frame_bgr.channels() < 3) return out;
    Image resized;
    ImageView view = frame_bgr;
    if (view.width() != kOrchardNormW || view.height() != kOrchardNormH) {
        resized = resize(view, kOrchardNormW, kOrchardNormH, InterpMode::Bilinear);
        view = resized.view();
    }
    constexpr int kW = kOrchardNormW;
    constexpr int kH = kOrchardNormH;
    const std::size_t n = static_cast<std::size_t>(kW) * static_cast<std::size_t>(kH);
    std::vector<std::uint8_t> gray(n, 0);
    std::vector<std::uint8_t> strokes(n, 0);

    const int tophat_min = active_orchard_profile().nameplate_tophat_min;
    // 1x15 horizontal opening (erode then dilate with radius 7) for top-hat contrast >= tophat_min.
    std::vector<std::uint8_t> row_min(kW, 0);
    for (int y = 72; y < 560; ++y) {
        const std::uint8_t* row = view.row(y);
        const std::size_t roff = static_cast<std::size_t>(y) * static_cast<std::size_t>(kW);
        for (int x = 0; x < kW; ++x) {
            const std::uint8_t* px = row + static_cast<std::size_t>(x) * 3u;
            gray[roff + static_cast<std::size_t>(x)] =
                static_cast<std::uint8_t>((px[0] * 114 + px[1] * 587 + px[2] * 299) / 1000);
        }
        // Horizontal erode (r=7)
        for (int x = 0; x < kW; ++x) {
            std::uint8_t m = 255;
            const int x0 = std::max(0, x - 7);
            const int x1 = std::min(kW - 1, x + 7);
            for (int k = x0; k <= x1; ++k) {
                const std::uint8_t v = gray[roff + static_cast<std::size_t>(k)];
                if (v < m) m = v;
            }
            row_min[static_cast<std::size_t>(x)] = m;
        }
        // Horizontal dilate (r=7) -> opening; top-hat = gray - opening >= 55 + low-light letter color
        for (int x = 0; x < kW; ++x) {
            if (y >= 480 && x < 450) continue;
            std::uint8_t op = 0;
            const int x0 = std::max(0, x - 7);
            const int x1 = std::min(kW - 1, x + 7);
            for (int k = x0; k <= x1; ++k) {
                const std::uint8_t v = row_min[static_cast<std::size_t>(k)];
                if (v > op) op = v;
            }
            const int tophat = static_cast<int>(gray[roff + static_cast<std::size_t>(x)]) - static_cast<int>(op);
            if (tophat < tophat_min) continue;
            const std::uint8_t* px = row + static_cast<std::size_t>(x) * 3u;
            if (px[0] >= 136 && px[1] >= 154 && px[2] >= 158) {
                strokes[roff + static_cast<std::size_t>(x)] = 1;
            }
        }
    }

    // Dilate 4x8 (ry=2, rx=4) to group letters into nameplate bands.
    std::vector<std::uint8_t> grouped(n, 0);
    for (int y = 72; y < 560; ++y) {
        for (int x = 0; x < kW; ++x) {
            if (!strokes[static_cast<std::size_t>(y) * static_cast<std::size_t>(kW) + static_cast<std::size_t>(x)]) continue;
            const int y0 = std::max(72, y - 1);
            const int y1 = std::min(559, y + 2);
            const int x0 = std::max(0, x - 4);
            const int x1 = std::min(kW - 1, x + 3);
            for (int gy = y0; gy <= y1; ++gy) {
                const std::size_t goff = static_cast<std::size_t>(gy) * static_cast<std::size_t>(kW);
                for (int gx = x0; gx <= x1; ++gx) {
                    grouped[goff + static_cast<std::size_t>(gx)] = 1;
                }
            }
        }
    }

    std::vector<std::uint8_t> vis(n, 0);
    std::vector<int> qx, qy;
    qx.reserve(1024);
    qy.reserve(1024);
    for (int y = 72; y < 560; ++y) {
        for (int x = 0; x < kW; ++x) {
            const std::size_t idx = static_cast<std::size_t>(y) * static_cast<std::size_t>(kW) + static_cast<std::size_t>(x);
            if (!grouped[idx] || vis[idx]) continue;
            vis[idx] = 1;
            qx.clear();
            qy.clear();
            qx.push_back(x);
            qy.push_back(y);
            int min_x = x, max_x = x, min_y = y, max_y = y;
            for (std::size_t head = 0; head < qx.size(); ++head) {
                const int cx = qx[head];
                const int cy = qy[head];
                if (cx < min_x) min_x = cx;
                if (cx > max_x) max_x = cx;
                if (cy < min_y) min_y = cy;
                if (cy > max_y) max_y = cy;
                for (int dy = -1; dy <= 1; ++dy) {
                    const int ny = cy + dy;
                    if (ny < 72 || ny >= 560) continue;
                    for (int dx = -1; dx <= 1; ++dx) {
                        if (dx == 0 && dy == 0) continue;
                        const int nx = cx + dx;
                        if (nx < 0 || nx >= kW) continue;
                        const std::size_t nidx = static_cast<std::size_t>(ny) * static_cast<std::size_t>(kW) + static_cast<std::size_t>(nx);
                        if (grouped[nidx] && !vis[nidx]) {
                            vis[nidx] = 1;
                            qx.push_back(nx);
                            qy.push_back(ny);
                        }
                    }
                }
            }
            const int bw = max_x - min_x + 1;
            const int bh = max_y - min_y + 1;
            if (bw >= 12 && bw <= 230 && bh >= 6 && bh <= 36) {
                out.push_back(Rect{min_x, min_y, bw, bh});
            }
        }
    }
    return out;
}

std::vector<std::uint8_t> OrchardSceneTrack::downsample_gray(const ImageView& bgr,
                                                             int& out_w,
                                                             int& out_h) {
    out_w = 0;
    out_h = 0;
    if (bgr.empty() || bgr.channels() < 3) return {};
    constexpr int kW = 160;
    constexpr int kH = 90;
    out_w = kW;
    out_h = kH;
    std::vector<std::uint8_t> gray(static_cast<std::size_t>(kW) * static_cast<std::size_t>(kH), 0);
    for (int y = 0; y < kH; ++y) {
        const int sy = std::min(bgr.height() - 1, (y * bgr.height()) / kH);
        const std::uint8_t* row = bgr.row(sy);
        for (int x = 0; x < kW; ++x) {
            const int sx = std::min(bgr.width() - 1, (x * bgr.width()) / kW);
            const std::uint8_t* px = row + sx * bgr.channels();
            const int g = (px[0] * 114 + px[1] * 587 + px[2] * 299) / 1000;
            gray[static_cast<std::size_t>(y) * static_cast<std::size_t>(kW) +
                 static_cast<std::size_t>(x)] = static_cast<std::uint8_t>(std::clamp(g, 0, 255));
        }
    }
    return gray;
}

void OrchardSceneTrack::reset(const ImageView& ref_bgr) {
    prev_bgr_ = ref_bgr.empty() ? Image{} : Image::from_view(ref_bgr);
    ref_gray_ = downsample_gray(ref_bgr, w_, h_);
    prev_gray_ = ref_gray_;
}

OrchardSceneDelta OrchardSceneTrack::update(const ImageView& cur_bgr) {
    OrchardSceneDelta out;
    int cw = 0, ch = 0;
    auto cur = downsample_gray(cur_bgr, cw, ch);
    if (cur.empty() || cw != w_ || ch != h_ || prev_gray_.size() != cur.size()) {
        return out;
    }

    // 检查帧间静止（接入三态运动可观测引擎，防止纯雪果园地面误报画面未动；参考帧回归仍沿用全局 MAD）。
    double mad_prev = 0.0;
    double mad_ref = 0.0;
    for (std::size_t i = 0; i < cur.size(); ++i) {
        mad_prev += std::abs(static_cast<int>(cur[i]) - static_cast<int>(prev_gray_[i]));
        mad_ref += std::abs(static_cast<int>(cur[i]) - static_cast<int>(ref_gray_[i]));
    }
    const auto& ocfg = active_orchard_profile();
    mad_prev /= static_cast<double>(cur.size());
    mad_ref /= static_cast<double>(cur.size());
    if (!prev_bgr_.empty() && prev_bgr_.width() == cur_bgr.width() && prev_bgr_.height() == cur_bgr.height()) {
        common::MotionObservabilityConfig orch_mcfg{};
        orch_mcfg.preset = common::MotionMaskPreset::ThirdPersonWorld;
        orch_mcfg.enable_far_band = true;
        orch_mcfg.stale_max_abs_diff = 0.0f;
        const common::MotionEvidence orch_me =
            common::evaluate_motion_evidence(prev_bgr_.view(), cur_bgr, {}, orch_mcfg);
        out.unchanged = (orch_me.verdict == common::MotionVerdict::ConfirmedStationary);
    } else {
        out.unchanged = (mad_prev < ocfg.scene_unchanged_mad);
    }
    out.restored = (mad_ref < ocfg.scene_restored_mad);

    // 中心区域网格块匹配估算稀疏平移 (dx, dy)
    constexpr int kPatch = 6;
    constexpr int kSearch = 6;
    std::vector<double> dxs;
    std::vector<double> dys;
    const std::size_t stride = static_cast<std::size_t>(w_);
    for (int gy = 20; gy <= h_ - 20; gy += 16) {
        for (int gx = 32; gx <= w_ - 32; gx += 24) {
            int best_sad = std::numeric_limits<int>::max();
            int best_dx = 0;
            int best_dy = 0;
            for (int dy = -kSearch; dy <= kSearch; ++dy) {
                for (int dx = -kSearch; dx <= kSearch; ++dx) {
                    int sad = 0;
                    for (int py = -kPatch; py <= kPatch; py += 2) {
                        for (int px = -kPatch; px <= kPatch; px += 2) {
                            const int a = prev_gray_[static_cast<std::size_t>(gy + py) * stride +
                                                     static_cast<std::size_t>(gx + px)];
                            const int b = cur[static_cast<std::size_t>(gy + py + dy) * stride +
                                              static_cast<std::size_t>(gx + px + dx)];
                            sad += std::abs(a - b);
                        }
                    }
                    if (sad < best_sad) {
                        best_sad = sad;
                        best_dx = dx;
                        best_dy = dy;
                    }
                }
            }
            dxs.push_back(static_cast<double>(best_dx));
            dys.push_back(static_cast<double>(best_dy));
        }
    }

    if (!dxs.empty()) {
        out.valid = true;
        out.dx = common::median_small(dxs) *
                 (static_cast<double>(kOrchardNormW) / static_cast<double>(w_));
        out.dy = common::median_small(dys) *
                 (static_cast<double>(kOrchardNormH) / static_cast<double>(h_));
        out.pitch_response = std::abs(out.dy);
    }
    prev_bgr_ = cur_bgr.empty() ? Image{} : Image::from_view(cur_bgr);
    prev_gray_ = std::move(cur);
    return out;
}

// ---------------------------------------------------------------------------
// End-to-End Android Orchard Runner
// ---------------------------------------------------------------------------

bool run_woodcut_orchard_route(TaskContext& ctx, const AutoWoodcuttingConfig& cfg) {
    if (!ctx.frames || !ctx.touch || !ctx.mapper || !ctx.clock) {
        ::petit::detail::emit_warn(ctx, "林区选树巡收：运行时上下文未就绪");
        return false;
    }
    ScopedWoodcuttingProfile woodcut_profile_scope(ctx.resolver);
    auto stopped = [&]() -> bool {
        return ctx.should_stop();
    };
    auto capture_frame = [&]() -> Image {
        auto res = ctx.frames->capture();
        return res.ok() ? std::move(res.value) : Image{};
    };

    // 空选树码：进入扫图取版本号模式，供用户选树生成选树码。
    if (common::trim_ascii_view(cfg.orchard_code).empty()) {
        Image snap = capture_frame();
        const std::string ver = OrchardSelection::compute_version(snap.view());
        ::petit::detail::emit_info(
            ctx,
            "林区选树巡收：未填写选树码，已完成当前视野指纹采样（版本 " + ver +
                "）。请在选树器中选择树木与禁行区后粘贴选树码。");
        return true;
    }

    std::string parse_err;
    const auto sel = OrchardSelection::parse(cfg.orchard_code, &parse_err);
    if (!sel.has_value()) {
        ::petit::detail::emit_warn(ctx, "林区选树巡收：选树码校验失败（" + parse_err + "）");
        return false;
    }

    const int heading_dir =
        (cfg.orchard_heading == "south") ? kOrchardHeadingSouth : kOrchardHeadingNorth;
    OrchardRoute route = OrchardRoute::from_selection(*sel, heading_dir);

    // 解析账号哈希（零 PII）并加载当日账本
    const std::filesystem::path ledger_dir =
        (!cfg.pi_root.empty() ? cfg.pi_root : std::filesystem::temp_directory_path()) /
        "orchard_ledger";
    std::string account_hash = "default";
    Image startup = capture_frame();
    if (!startup.empty() && ctx.ocr) {
        const std::string salt =
            AccountUidReader::load_or_create_local_salt(ledger_dir / "uid_salt.txt");
        const auto det = AccountUidReader::detect_account_hash(ctx, startup.view(), salt);
        if (det.recognized) {
            account_hash = OrchardLedger::sanitize_account_hash(det.account_hash);
        }
    }

    const std::int64_t now_epoch =
        (cfg.now_epoch_sec_override > 0) ? cfg.now_epoch_sec_override
                                         : static_cast<std::int64_t>(std::time(nullptr));
    const std::string day_key = format_utc8_day_key(now_epoch);
    OrchardLedger ledger;
    ledger.account_hash = account_hash;
    ledger.day_key = day_key;
    const auto ledger_path = OrchardLedger::ledger_file_path(ledger_dir, account_hash);
    (void)ledger.load_from_file(ledger_path, day_key);

    ::petit::detail::emit_info(
        ctx,
        "林区选树巡收：已加载选树码（版本 " + sel->version + "，树木 " +
            std::to_string(sel->trees.size()) + " 棵，禁行点 " +
            std::to_string(sel->blocked.size()) + " 个，朝向 " +
            (heading_dir > 0 ? "北" : "南") + "）");

    VirtualJoystick joy(*ctx.touch, *ctx.mapper, *ctx.clock);
    joy.set_external_stop_probe(stopped);
    WoodcutSessionOps ops(ctx, cfg, "林区选树巡收");
    OrchardHarvestLog harvest_log;
    OrchardReceipts receipts;

    const Rect safe = ctx.mapper->safe_rect();
    const int max_trees = cfg.effective_max_trees();
    int visited = 0;

    auto observe_wood_toast = [&](int& dst_wood) {
        if (!ctx.ocr) return;
        const Image post = capture_frame();
        if (post.empty()) return;
        const Rect toast_roi = HarvestToastOcr::toast_stack_roi(*ctx.mapper);
        const auto hits = ctx.ocr->recognize(post.view(), toast_roi);
        const auto rows = parse_wood_toast_rows(hits, safe.h / 720.0);
        const auto added = receipts.observe(rows, post.view().subview(toast_roi));
        for (const auto& r : added) {
            dst_wood += r.count;
        }
    };

    // 按列分桶并沿 heading 方向排序（north: y 降序；south: y 升序）
    std::vector<std::size_t> order(route.trees.size());
    for (std::size_t idx = 0; idx < route.trees.size(); ++idx) order[idx] = idx;
    const double col_w = std::max(1.0, route.spacing);
    std::stable_sort(order.begin(), order.end(), [&](std::size_t a, std::size_t b) {
        const auto& ta = route.trees[a].center;
        const auto& tb = route.trees[b].center;
        const int ca = static_cast<int>(std::floor(ta.x / col_w));
        const int cb = static_cast<int>(std::floor(tb.x / col_w));
        if (ca != cb) return ca < cb;
        return (heading_dir > 0) ? (ta.y > tb.y) : (ta.y < tb.y);
    });

    std::vector<bool> done(route.trees.size(), false);
    for (const std::size_t i : order) {
        PETIT_OP_ROUND(ctx);
        if (ops.stopped()) break;
        if (max_trees > 0 && visited >= max_trees) break;

        const OrchardTree& tree = route.trees[i];
        const int reserved = ledger.reserve_tree(tree.center, 3);
        if (reserved <= 0) {
            done[i] = true;
            continue;
        }

        // 执行挥斧并核对木材到账
        PETIT_OP_SPAN(common::OpCategory::Action, "chop");
        receipts.reset();
        OrchardAttempt attempt;
        attempt.reserved = reserved;
        attempt.levels.push_back(reserved);

        const double chop_start = ctx.clock->now_s();
        for (int hit_i = 0; hit_i < reserved && !stopped(); ++hit_i) {
            Image pre = capture_frame();
            if (pre.empty()) break;

            // 低体力检查与自动补食（统一委托 L2 AutoEatService + GuardPolicy::woodcutting()）
            if (ops.is_low_stamina_now(pre.view(), joy)) {
                if (!cfg.auto_eat || stopped()) {
                    ::petit::detail::emit_warn(ctx, "林区选树巡收：体力不足，已停手");
                    return false;
                }
                if (!ops.try_safe_eat(pre, joy, /*log_unconfirmed=*/true)) {
                    ::petit::detail::emit_warn(ctx, "林区选树巡收：补食未确认，已停手");
                    return false;
                }
            }

            // 视野偏离时有界微调水平朝向并复核可见度
            const auto& ocfg = active_orchard_profile();
            bool visible = (orchard_visible_score(pre.view()) >= ocfg.visible_foliage_min_score);
            for (int vis_try = 0; !visible && vis_try < 2 && !stopped(); ++vis_try) {
                (void)joy.slew_camera(tree.side > 0 ? 45.0 : -45.0, 0.0, /*keep_contact_held=*/true);
                ops.wait(0.15);
                const Image recheck = capture_frame();
                if (recheck.empty()) break;
                visible = (orchard_visible_score(recheck.view()) >= ocfg.visible_foliage_min_score);
            }
            if (!visible) break;

            (void)joy.tap_slot("cast_button", 0.05, false);
            ops.wait(0.45);
            attempt.levels.push_back(std::max(0, reserved - (hit_i + 1)));

            observe_wood_toast(attempt.direct_wood);
        }

        // 等待结算帧（上限由 orchard.chop_settle_max_s 控制，默认 5.0s）
        const double settle_max_s = active_orchard_profile().chop_settle_max_s;
        while (!stopped() && !receipts.settled(ctx.clock->now_s() - chop_start) &&
               (ctx.clock->now_s() - chop_start) < settle_max_s) {
            ops.wait(0.25);
            observe_wood_toast(attempt.recovered_wood);
        }

        // 收到停止信号时跳过未完成树的 done/账本落盘，避免中断树被误记为已采收。
        if (stopped()) {
            break;
        }

        const std::string status = attempt.status();
        const int hits_consumed =
            attempt.hit() ? (attempt.levels.front() - attempt.levels.back()) : 0;
        harvest_log.record(tree.index, attempt, receipts.credited_by_wood());
        ledger.record_result(tree.center, sel->version, status, attempt.total_wood(), hits_consumed);
        (void)ledger.save_to_file(ledger_path);
        done[i] = true;
        ++visited;
        ::petit::detail::emit_woodcutting_progress(ctx, visited, status);
    }

    joy.release_all();
    const auto sum = harvest_log.summary();
    ::petit::detail::emit_info(
        ctx,
        "林区选树巡收结束：已核对 " + std::to_string(visited) + " 棵（到账确认 " +
            std::to_string(sum.verified) + " / 部分 " + std::to_string(sum.partial) +
            " / 无回执 " + std::to_string(sum.no_receipt) + " / 未命中 " +
            std::to_string(sum.unconfirmed) + "，木材合计 " +
            std::to_string(sum.total_wood) + "）");
    return !stopped();
}

} // namespace petit::nav
