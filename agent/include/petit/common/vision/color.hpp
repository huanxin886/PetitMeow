#pragma once

#include <algorithm>
#include <cstdint>
#include <string_view>

namespace petit::common {

// Rec.601 亮度公式（0.299 R + 0.587 G + 0.114 B），与 OpenCV cvtColor BGR2GRAY 保持一致。
inline double luma_rec601(std::uint8_t b, std::uint8_t g, std::uint8_t r) noexcept {
    return 0.114 * static_cast<double>(b) +
           0.587 * static_cast<double>(g) +
           0.299 * static_cast<double>(r);
}

inline std::uint8_t luma_rec601_u8(std::uint8_t b, std::uint8_t g, std::uint8_t r) noexcept {
    // 整数定点数近似（29*B + 150*G + 77*R + 128) >> 8，消除逐像素浮点开销。
    const std::uint32_t y = (29u * b + 150u * g + 77u * r + 128u) >> 8;
    return static_cast<std::uint8_t>(y > 255u ? 255u : y);
}

// Rec.709 亮度公式（0.2126 R + 0.7152 G + 0.0722 B），供高对比度 UI / 霓虹图标识别复用。
inline double luma_rec709(std::uint8_t b, std::uint8_t g, std::uint8_t r) noexcept {
    return 0.0722 * static_cast<double>(b) +
           0.7152 * static_cast<double>(g) +
           0.2126 * static_cast<double>(r);
}

// 计算 BGR 像素的 HSV 饱和度 S（[0, 1] 与 [0, 255] 版本）。
inline double bgr_saturation_f(std::uint8_t b, std::uint8_t g, std::uint8_t r) noexcept {
    const int mx = std::max({static_cast<int>(b), static_cast<int>(g), static_cast<int>(r)});
    if (mx <= 0) {
        return 0.0;
    }
    const int mn = std::min({static_cast<int>(b), static_cast<int>(g), static_cast<int>(r)});
    return static_cast<double>(mx - mn) / static_cast<double>(mx);
}

inline std::uint8_t bgr_saturation_u8(std::uint8_t b, std::uint8_t g, std::uint8_t r) noexcept {
    const int mx = std::max({static_cast<int>(b), static_cast<int>(g), static_cast<int>(r)});
    if (mx <= 0) {
        return 0;
    }
    const int mn = std::min({static_cast<int>(b), static_cast<int>(g), static_cast<int>(r)});
    return static_cast<std::uint8_t>(((mx - mn) * 255 + mx / 2) / mx);
}

// 游戏通用稀有度色板分级（白/绿/蓝/紫/金/彩，供渔获、烹饪、图鉴与奖励卡片复用）。
enum class RarityTier : std::uint8_t {
    Unknown = 0,
    Common,    // 灰白
    Uncommon,  // 绿色
    Rare,      // 蓝色
    Epic,      // 紫色
    Legendary, // 金橙
};

constexpr std::string_view rarity_tier_name(RarityTier tier) noexcept {
    switch (tier) {
    case RarityTier::Unknown: return "unknown";
    case RarityTier::Common: return "common";
    case RarityTier::Uncommon: return "uncommon";
    case RarityTier::Rare: return "rare";
    case RarityTier::Epic: return "epic";
    case RarityTier::Legendary: return "legendary";
    }
    return "unknown";
}

// 基于 BGR 像素色相/饱和度粗分物品稀有度边框主色。
inline RarityTier classify_rarity_bgr(std::uint8_t b, std::uint8_t g, std::uint8_t r) noexcept {
    const int bi = static_cast<int>(b);
    const int gi = static_cast<int>(g);
    const int ri = static_cast<int>(r);
    const int mx = std::max({bi, gi, ri});
    const int mn = std::min({bi, gi, ri});
    const int delta = mx - mn;
    if (mx < 60) {
        return RarityTier::Unknown;
    }
    if (delta < 28) {
        return RarityTier::Common;
    }
    if (ri >= 195 && gi >= 140 && gi <= 225 && bi <= 115 && (ri - bi) >= 90) {
        return RarityTier::Legendary;
    }
    if (ri >= 130 && bi >= 145 && (ri - gi) >= 35 && (bi - gi) >= 35) {
        return RarityTier::Epic;
    }
    if (bi >= 150 && (bi - ri) >= 45 && bi >= gi) {
        return RarityTier::Rare;
    }
    if (gi >= 135 && (gi - ri) >= 30 && (gi - bi) >= 25) {
        return RarityTier::Uncommon;
    }
    return RarityTier::Unknown;
}

} // namespace petit::common
