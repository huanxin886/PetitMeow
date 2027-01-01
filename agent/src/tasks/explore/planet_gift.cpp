#include "petit/planet_gift.hpp"

#include <algorithm>
#include <cmath>
#include <iomanip>
#include <sstream>

#include "petit/png_loader.hpp"

namespace petit {

namespace {

constexpr std::array<const char*, 5> kTemplateFiles = {
    "exploration/planet_gift/prompt.png",
    "exploration/planet_gift/panel.png",
    "exploration/planet_gift/box.png",
    "exploration/planet_gift/name.png",
    "exploration/planet_gift/send.png",
};

// 720p 基准 ROI（x, y, w, h），与上游 planet_gift.py _REGIONS 精确一致。
constexpr std::array<Rect, 5> kRegions720 = {{
    {730, 170, 460, 475}, // prompt
    {825, 0, 235, 115},   // panel
    {860, 56, 330, 564},  // box
    {535, 120, 375, 215}, // name
    {520, 330, 420, 320}, // send
}};

Image invert_gray8(const ImageView& src) {
    if (src.empty() || src.channels() != 1) return {};
    Image out(src.width(), src.height(), PixelFormat::Gray8);
    for (int y = 0; y < src.height(); ++y) {
        const std::uint8_t* in_row = src.row(y);
        std::uint8_t* out_row = out.row(y);
        for (int x = 0; x < src.width(); ++x) {
            out_row[x] = static_cast<std::uint8_t>(255u - in_row[x]);
        }
    }
    return out;
}

Rect map_roi_720(const Rect& r720, const CoordMapper& mapper, int frame_w, int frame_h) {
    const double sc = mapper.scale();
    const int x0 = std::clamp(static_cast<int>(std::lround(r720.x * sc)), 0, std::max(0, frame_w - 1));
    const int y0 = std::clamp(static_cast<int>(std::lround(r720.y * sc)), 0, std::max(0, frame_h - 1));
    const int x1 = std::clamp(static_cast<int>(std::lround((r720.x + r720.w) * sc)), x0 + 1, frame_w);
    const int y1 = std::clamp(static_cast<int>(std::lround((r720.y + r720.h) * sc)), y0 + 1, frame_h);
    return Rect{x0, y0, x1 - x0, y1 - y0};
}

} // namespace

bool PlanetGiftHelper::is_valid_send_relative_offset(double dx_720, double dy_720) noexcept {
    return dx_720 >= kRelDxMin720 && dx_720 <= kRelDxMax720 &&
           dy_720 >= kRelDyMin720 && dy_720 <= kRelDyMax720;
}

bool PlanetGiftHelper::init_from_resolver(const ResourceResolver& resolver) {
    ready_ = false;
    cached_scale_ = -1.0;
    for (std::size_t i = 0; i < kKeyCount; ++i) {
        const auto path = resolver.resolve_image(kTemplateFiles[i]);
        if (!path.has_value()) return false;
        const auto loaded = load_png_file(*path);
        if (!loaded.ok() || loaded.value.empty()) return false;
        base_gray_[i] = to_gray8(loaded.value.view());
        if (base_gray_[i].empty()) return false;
    }
    ready_ = rebuild_scaled_bank(1.0);
    return ready_;
}

bool PlanetGiftHelper::rebuild_scaled_bank(double scale) {
    const double quantized = std::round(std::clamp(scale, 0.4, 3.0) * 100.0) / 100.0;
    if (std::abs(quantized - cached_scale_) < 1e-6 && !scaled_bank_[0].empty()) {
        return true;
    }
    static constexpr std::array<double, 5> kCoarseScales = {1.0, 0.95, 1.05, 0.90, 1.10};
    static constexpr std::array<double, 9> kFineScales = {1.0, 0.96, 1.04, 0.92, 1.08, 0.88, 1.12, 0.84, 1.16};

    for (std::size_t i = 0; i < kKeyCount; ++i) {
        scaled_bank_[i].clear();
        const bool fine = (i == kName || i == kSend);
        const auto add_scale = [&](double s) {
            const int tw = std::max(4, static_cast<int>(std::lround(base_gray_[i].width() * s * quantized)));
            const int th = std::max(4, static_cast<int>(std::lround(base_gray_[i].height() * s * quantized)));
            Image g = (tw == base_gray_[i].width() && th == base_gray_[i].height())
                          ? base_gray_[i].clone()
                          : resize(base_gray_[i].view(), tw, th, InterpMode::Bilinear);
            TemplateVariant v{};
            if (i == kSend) {
                v.inverted_gray = invert_gray8(g.view());
            }
            v.gray = std::move(g);
            scaled_bank_[i].push_back(std::move(v));
        };
        if (fine) {
            for (double s : kFineScales) add_scale(s);
        } else {
            for (double s : kCoarseScales) add_scale(s);
        }
    }
    cached_scale_ = quantized;
    return true;
}

PlanetGiftHelper::LocateHit PlanetGiftHelper::locate(const ImageView& gray,
                                                     Key key,
                                                     const CoordMapper& mapper) const {
    LocateHit best{};
    const Rect roi_rect = map_roi_720(kRegions720[key], mapper, gray.width(), gray.height());
    if (roi_rect.w <= 0 || roi_rect.h <= 0) return best;
    const ImageView roi = gray.subview(roi_rect);
    const auto& variants = scaled_bank_[key];

    for (std::size_t idx = 0; idx < variants.size(); ++idx) {
        const auto& var = variants[idx];
        if (roi.width() < var.gray.width() || roi.height() < var.gray.height()) continue;
        MatchResult m = match_template_best(roi, var.gray.view(), MatchMethod::CCoeffNormed);
        double score = m.valid ? m.score : -1.0;
        Point loc = m.location;
        if (key == kSend && !var.inverted_gray.empty()) {
            // 聚焦态「赠送」按钮文字与底色可能反色：CCoeff(I, 255-T) == -CCoeff(I, T)，取大即 |TM_CCOEFF_NORMED|。
            const MatchResult inv = match_template_best(roi, var.inverted_gray.view(), MatchMethod::CCoeffNormed);
            if (inv.valid && inv.score > score) {
                score = inv.score;
                loc = inv.location;
            }
        }
        if (score > best.score) {
            best.score = score;
            best.center = Point{
                roi_rect.x + loc.x + var.gray.width() / 2,
                roi_rect.y + loc.y + var.gray.height() / 2,
            };
        }
        if (key == kPrompt && idx == 0 && score < kPromptEarlyExitThreshold) {
            break;
        }
        if (score >= kHighConfidenceBreak) {
            break;
        }
    }
    return best;
}

PlanetGiftHelper::StepOutcome PlanetGiftHelper::step(const ImageView& frame_bgr,
                                                     const CoordMapper& mapper,
                                                     double now_s,
                                                     const std::function<double()>& clock_now_s,
                                                     const std::function<bool(Point)>& tap_fn,
                                                     const std::function<void(const std::string&)>& log_fn) {
    if (!ready_ || frame_bgr.empty() || frame_bgr.width() < frame_bgr.height() || now_s < until_s_) {
        return StepOutcome::None;
    }
    if (stage_ != Stage::Ready && now_s >= deadline_s_) {
        if (log_fn) {
            log_fn("自动赠礼超时：" + (details_.empty() ? std::string("未找到礼物面板或礼盒图标") : details_));
        }
        stage_ = Stage::Ready;
        panel_misses_ = 0;
        details_.clear();
        until_s_ = now_s + 1.0;
        return StepOutcome::None;
    }

    const double sc = std::max(0.4, mapper.scale());
    rebuild_scaled_bank(sc);
    const Image gray = to_gray8(frame_bgr);
    if (gray.empty()) return StepOutcome::None;

    const LocateHit panel_hit = locate(gray.view(), kPanel, mapper);
    const bool panel_open = panel_hit.score >= kPanelThreshold;
    if (stage_ == Stage::Selected && !panel_open) {
        ++panel_misses_;
        if (panel_misses_ >= 2) {
            stage_ = Stage::Ready;
            panel_misses_ = 0;
            details_.clear();
        }
        return StepOutcome::None;
    }
    panel_misses_ = 0;

    if (panel_open) {
        const LocateHit name_hit = locate(gray.view(), kName, mapper);
        const LocateHit send_hit = locate(gray.view(), kSend, mapper);
        const double dx_720 = static_cast<double>(send_hit.center.x - name_hit.center.x) / sc;
        const double dy_720 = static_cast<double>(send_hit.center.y - name_hit.center.y) / sc;
        {
            std::ostringstream oss;
            oss << std::fixed << std::setprecision(2)
                << "礼盒名称 " << name_hit.score << "，赠送按钮 " << send_hit.score
                << "，相对位置 (" << static_cast<int>(std::lround(dx_720)) << ", "
                << static_cast<int>(std::lround(dy_720)) << ")";
            details_ = oss.str();
        }
        if (name_hit.score >= kNameThreshold &&
            send_hit.score >= kSendThreshold &&
            is_valid_send_relative_offset(dx_720, dy_720)) {
            const bool ok = tap_fn && tap_fn(send_hit.center);
            const double end_s = clock_now_s ? clock_now_s() : now_s;
            until_s_ = end_s + kSendCooldownS;
            stage_ = Stage::Ready;
            details_.clear();
            if (log_fn) {
                log_fn(ok ? "已点击赠送，暂停识别 5 秒" : "赠送点击失败，5 秒后重新识别");
            }
            return ok ? StepOutcome::SentGift : StepOutcome::InputFailed;
        }
        if (stage_ == Stage::Selected) {
            return StepOutcome::None;
        }
        const LocateHit box_hit = locate(gray.view(), kBox, mapper);
        if (box_hit.score < kBoxThreshold) {
            return StepOutcome::None;
        }
        const bool ok = tap_fn && tap_fn(box_hit.center);
        const double end_s = clock_now_s ? clock_now_s() : now_s;
        details_.clear();
        stage_ = ok ? Stage::Selected : Stage::Ready;
        deadline_s_ = end_s + kPanelTimeoutS;
        until_s_ = end_s + (ok ? kPanelDelayS : kSendCooldownS);
        if (log_fn) {
            log_fn(ok ? "已点击友情惊喜礼盒" : "自动赠礼输入失败，5 秒后重新识别");
        }
        return ok ? StepOutcome::SelectedBox : StepOutcome::InputFailed;
    }

    if (stage_ == Stage::Ready) {
        const LocateHit prompt_hit = locate(gray.view(), kPrompt, mapper);
        if (prompt_hit.score >= kPromptThreshold) {
            const bool ok = tap_fn && tap_fn(prompt_hit.center);
            const double end_s = clock_now_s ? clock_now_s() : now_s;
            details_.clear();
            stage_ = ok ? Stage::Opening : Stage::Ready;
            deadline_s_ = end_s + kPanelTimeoutS;
            until_s_ = end_s + (ok ? kPanelDelayS : kSendCooldownS);
            if (log_fn) {
                log_fn(ok ? "已触发放置赠礼" : "自动赠礼输入失败，5 秒后重新识别");
            }
            return ok ? StepOutcome::OpenedStand : StepOutcome::InputFailed;
        }
    }
    return StepOutcome::None;
}

} // namespace petit
