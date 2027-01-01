#include "petit/rhythm_free_press.hpp"

#include <algorithm>
#include <array>
#include <cmath>
#include <cstddef>
#include <cstdint>
#include <utility>

namespace petit {
namespace {

constexpr double kTimeEpsS = 1e-9;

// 零状态安全 32 位确定性 PRNG（Mulberry32 变体）：即使 rng_state==0 也具有完整 2^32 周期与均匀低位分布。
std::uint32_t next_u32(std::uint32_t& state) noexcept {
    state += 0x9E3779B9u;
    std::uint32_t z = state;
    z = (z ^ (z >> 16u)) * 0x85EBCA6Bu;
    z = (z ^ (z >> 13u)) * 0xC2B2AE35u;
    return z ^ (z >> 16u);
}

double next_unit(std::uint32_t& state) noexcept {
    return static_cast<double>(next_u32(state)) / 4294967296.0;
}

double sample_uniform(std::uint32_t& state, double lo, double hi) noexcept {
    if (hi <= lo) {
        return lo;
    }
    return lo + (hi - lo) * next_unit(state);
}

std::size_t next_index(std::uint32_t& state, std::size_t bound) noexcept {
    if (bound <= 1u) {
        return 0u;
    }
    return static_cast<std::size_t>(
        (static_cast<std::uint64_t>(next_u32(state)) * static_cast<std::uint64_t>(bound)) >> 32u);
}

} // namespace

const char* rhythm_free_key_to_string(RhythmFreeKey key) noexcept {
    switch (key) {
    case RhythmFreeKey::A: return "A";
    case RhythmFreeKey::W: return "W";
    case RhythmFreeKey::D: return "D";
    }
    return "W";
}

const char* rhythm_free_key_to_point_slot(RhythmFreeKey key) noexcept {
    switch (key) {
    case RhythmFreeKey::A: return "rhythm_key_a";
    case RhythmFreeKey::W: return "rhythm_key_w";
    case RhythmFreeKey::D: return "rhythm_key_d";
    }
    return "rhythm_key_w";
}

void RhythmFreePressController::reset() noexcept {
    confirm_streak_ = 0;
    active_ = false;
    last_hit_at_s_ = 0.0;
    next_press_at_s_ = 0.0;
    last_key_.reset();
    bag_.clear();
}

double RhythmFreePressController::sample_combo_gap_s(std::uint32_t& rng_state) noexcept {
    return sample_uniform(rng_state, kComboGapMinS, kComboGapMaxS);
}

RhythmFreeKey RhythmFreePressController::draw_first_key(std::uint32_t& rng_state) {
    if (bag_.empty()) {
        bag_ = {RhythmFreeKey::A, RhythmFreeKey::W, RhythmFreeKey::D};
        for (std::size_t i = bag_.size() - 1u; i > 0u; --i) {
            const std::size_t j = next_index(rng_state, i + 1u);
            std::swap(bag_[i], bag_[j]);
        }
    }
    if (last_key_.has_value()) {
        for (std::size_t i = 0u; i < bag_.size(); ++i) {
            if (bag_[i] != *last_key_) {
                const RhythmFreeKey picked = bag_[i];
                bag_.erase(bag_.begin() + static_cast<std::ptrdiff_t>(i));
                return picked;
            }
        }
    }
    // 袋中仅剩与 last_key 相同的唯一元素时直接取用，保持 3 轮周期内 A/W/D 严格无偏覆盖。
    const RhythmFreeKey picked = bag_.front();
    bag_.erase(bag_.begin());
    return picked;
}

std::vector<RhythmFreeKey> RhythmFreePressController::generate_gesture(std::uint32_t& rng_state) {
    const double roll = next_unit(rng_state);
    std::size_t length = 1u;
    if (roll < kSingleChance) {
        length = 1u;
    } else if (roll < (1.0 - kTripleChance)) {
        length = 2u;
    } else {
        length = 3u;
    }

    static constexpr std::array<RhythmFreeKey, 3> kAllKeys = {
        RhythmFreeKey::A, RhythmFreeKey::W, RhythmFreeKey::D};

    std::vector<RhythmFreeKey> keys;
    keys.reserve(length);
    keys.push_back(draw_first_key(rng_state));
    while (keys.size() < length) {
        if (next_unit(rng_state) < kRepeatChance) {
            keys.push_back(keys.back());
        } else {
            keys.push_back(kAllKeys[next_index(rng_state, kAllKeys.size())]);
        }
    }
    last_key_ = keys.back();
    return keys;
}

std::vector<RhythmFreeKey> RhythmFreePressController::step(double now_s,
                                                           bool detected,
                                                           bool banner_active,
                                                           std::uint32_t& rng_state) {
    // 正式演奏横幅一出现立即硬复位，防止开演瞬间残余试按干扰第一小节。
    if (banner_active) {
        reset();
        return {};
    }

    if (!detected) {
        confirm_streak_ = 0;
        if (active_ && (now_s - last_hit_at_s_) + kTimeEpsS >= kExitDebounceS) {
            reset();
        }
        // 1.5s 退出防抖仅维持阶段状态，漏检帧严禁下发任何按键。
        return {};
    }

    ++confirm_streak_;
    last_hit_at_s_ = now_s;
    if (!active_) {
        if (confirm_streak_ >= kConfirmPolls) {
            active_ = true;
            next_press_at_s_ = now_s + sample_uniform(rng_state, kFirstDelayMinS, kFirstDelayMaxS);
        }
        return {};
    }

    if (now_s + kTimeEpsS < next_press_at_s_) {
        return {};
    }

    std::vector<RhythmFreeKey> keys = generate_gesture(rng_state);
    next_press_at_s_ = now_s + sample_uniform(rng_state, kIntervalMinS, kIntervalMaxS);
    return keys;
}

double detect_free_press_score(const ImageView& frame,
                               const ImageView& tpl_rgba_or_bgr,
                               bool banner_fast_hit,
                               const CoordMapper* mapper) {
    // 硬守卫：横幅快速色块已命中时直接返回 0.0，绝不与正式 LISTEN/PLAY 阶段争抢。
    if (banner_fast_hit) {
        return 0.0;
    }
    if (frame.empty() || tpl_rgba_or_bgr.empty() || frame.channels() < 3 ||
        (tpl_rgba_or_bgr.channels() != 3 && tpl_rgba_or_bgr.channels() != 4)) {
        return 0.0;
    }

    Rect search_roi = kFreePressRoi;
    double scale_x = 1.0;
    double scale_y = 1.0;
    if (mapper != nullptr) {
        // 以 720p 底部中心 (640, 720) 为锚点映射 kFreePressRoi{520, 495, 240, 95}，兼容异形屏与 1080p。
        search_roi = mapper->map_roi(RoiSpec{
            Anchor::BottomCenter,
            static_cast<double>(kFreePressRoi.x) - 640.0,
            static_cast<double>(kFreePressRoi.y) - 720.0,
            static_cast<double>(kFreePressRoi.w),
            static_cast<double>(kFreePressRoi.h),
        });
        const double vscale = mapper->vertical_scale();
        if (vscale < 0.999) {
            const int pad_y = std::max(1, static_cast<int>(std::lround(3.0 * std::max(0.25, mapper->scale()))));
            search_roi = CoordMapper::scale_bottom_anchored_roi(
                search_roi, mapper->safe_rect().bottom(), frame.height(), vscale, pad_y);
        }
        const double ui_scale = std::max(0.25, mapper->scale());
        scale_x = ui_scale;
        scale_y = ui_scale * vscale;
    }
    search_roi = search_roi.clamped(frame.width(), frame.height());
    if (search_roi.empty()) {
        return 0.0;
    }

    const Bgr24View crop_bgr(frame.subview(search_roi));
    if (crop_bgr.empty()) {
        return 0.0;
    }

    const bool has_alpha = (tpl_rgba_or_bgr.channels() == 4);
    Image tpl_bgr = to_bgr24(tpl_rgba_or_bgr);
    Image tpl_alpha = has_alpha ? extract_alpha_channel(tpl_rgba_or_bgr) : Image{};
    if (tpl_bgr.empty()) {
        return 0.0;
    }

    if (std::abs(scale_x - 1.0) >= 0.02 || std::abs(scale_y - 1.0) >= 0.02) {
        const int dst_w = std::max(2, static_cast<int>(std::lround(static_cast<double>(tpl_bgr.width()) * scale_x)));
        const int dst_h = std::max(2, static_cast<int>(std::lround(static_cast<double>(tpl_bgr.height()) * scale_y)));
        const InterpMode mode = (dst_w > tpl_bgr.width() || dst_h > tpl_bgr.height())
                                    ? InterpMode::Bilinear
                                    : InterpMode::Area;
        tpl_bgr = resize(tpl_bgr.view(), dst_w, dst_h, mode);
        if (has_alpha && !tpl_alpha.empty()) {
            tpl_alpha = resize(tpl_alpha.view(), dst_w, dst_h, InterpMode::Nearest);
        }
    }

    if (tpl_bgr.width() > crop_bgr.view().width() || tpl_bgr.height() > crop_bgr.view().height()) {
        return 0.0;
    }

    const MatchResult mr = match_template_best(
        crop_bgr.view(),
        tpl_bgr.view(),
        MatchMethod::CCoeffNormed,
        has_alpha ? tpl_alpha.view() : ImageView{});
    if (!mr.valid || !std::isfinite(mr.score)) {
        return 0.0;
    }
    return std::clamp(mr.score, 0.0, 1.0);
}

} // namespace petit
