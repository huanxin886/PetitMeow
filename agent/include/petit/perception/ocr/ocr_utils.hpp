#pragma once

#include <array>
#include <concepts>
#include <cstddef>
#include <initializer_list>
#include <optional>
#include <span>
#include <string>
#include <string_view>
#include <vector>

#include "petit/common/runtime/error.hpp"
#include "petit/common/text/ascii_str.hpp"
#include "petit/common/text/utf8.hpp"
#include "petit/image.hpp"
#include "petit/types.hpp"

namespace petit::perception {

// 鸭子类型约束：兼容 petit::IOcrProvider 及离线单测 Mock，零向上依赖 tasks.hpp。
template <typename T>
concept OcrProviderLike = requires(T& provider, const ImageView& frame, const Rect& roi) {
    { provider.recognize(frame, roi) } -> std::convertible_to<std::vector<OcrHit>>;
};

// 支持携带 OcrOptions（如 only_rec / model）的扩展 OCR 提供者约束。
template <typename T>
concept OcrOptionsProviderLike =
    OcrProviderLike<T> &&
    requires(T& provider, const ImageView& frame, const Rect& roi, const OcrOptions& options) {
        { provider.recognize(frame, roi, options) } -> std::convertible_to<std::vector<OcrHit>>;
    };

// 兼容 FramePerception 等单帧 OCR 缓存的轻量概念约束，避免头文件循环依赖。
template <typename Cache, typename Provider>
concept OcrCacheLike =
    OcrProviderLike<Provider> &&
    requires(Cache& cache, Provider& provider, const Rect& roi, int tolerance_px) {
        { cache.get_ocr_roi(provider, roi, tolerance_px) } -> std::same_as<Result<std::vector<OcrHit>>>;
    };

// 提取非空 OCR 文本列表，替代各模块散落的重复过滤循环。
[[nodiscard]] inline std::vector<std::string> extract_ocr_texts(std::span<const OcrHit> hits) {
    std::vector<std::string> out;
    out.reserve(hits.size());
    for (const auto& h : hits) {
        if (!h.text.empty()) {
            out.push_back(h.text);
        }
    }
    return out;
}

// 判定文本是否含中英文句子标点：用于拦截配置说明/提示长句被误判为短按钮。
[[nodiscard]] inline bool has_sentence_punctuation(std::string_view text) noexcept {
    static constexpr std::array<std::string_view, 23> kSentencePuncts = {
        "。", "，", "；", "：", "、", "？", "！", "（", "）", "「", "」", "【", "】",
        ".", ",", ";", ":", "?", "!", "(", ")", "[", "]",
    };
    return common::contains_any(text, kSentencePuncts);
}

// 严格匹配按钮短标签：
// 1. 先按去除首尾 ASCII 空白后的完全一致匹配；
// 2. 仅当显式允许 max_extra_codepoints > 0 时放宽为子串包含，且强制拒绝含句子标点或超长文本，防止前台误点。
[[nodiscard]] inline std::optional<OcrHit> find_ocr_button_label(
    std::span<const OcrHit> hits,
    std::span<const std::string_view> keywords,
    std::size_t max_extra_codepoints = 0) {
    for (const std::string_view kw : keywords) {
        if (kw.empty()) {
            continue;
        }
        for (const auto& h : hits) {
            if (common::trim_ascii_view(h.text) == kw) {
                return h;
            }
        }
    }
    if (max_extra_codepoints == 0) {
        return std::nullopt;
    }
    for (const std::string_view kw : keywords) {
        if (kw.empty()) {
            continue;
        }
        const std::size_t kw_cp = common::utf8_codepoint_count(kw);
        for (const auto& h : hits) {
            const std::string_view trimmed = common::trim_ascii_view(h.text);
            if (trimmed.empty() || has_sentence_punctuation(trimmed)) {
                continue;
            }
            if (trimmed.find(kw) == std::string_view::npos) {
                continue;
            }
            if (common::utf8_codepoint_count(trimmed) <= kw_cp + max_extra_codepoints) {
                return h;
            }
        }
    }
    return std::nullopt;
}

[[nodiscard]] inline std::optional<OcrHit> find_ocr_button_label(
    std::span<const OcrHit> hits,
    std::initializer_list<std::string_view> keywords,
    std::size_t max_extra_codepoints = 0) {
    return find_ocr_button_label(
        hits,
        std::span<const std::string_view>(keywords.begin(), keywords.size()),
        max_extra_codepoints);
}

namespace detail {

template <typename KeywordRange>
[[nodiscard]] inline std::optional<OcrHit> find_ocr_any_impl(
    std::span<const OcrHit> hits,
    const KeywordRange& keywords,
    bool exact) {
    for (const auto& kw_raw : keywords) {
        const std::string_view kw(kw_raw);
        if (kw.empty()) {
            continue;
        }
        for (const auto& h : hits) {
            if (exact ? (h.text == kw) : (h.text.find(kw) != std::string::npos)) {
                return h;
            }
        }
    }
    return std::nullopt;
}

} // namespace detail

// 按关键词优先级查找首个匹配的 OCR 命中（exact=true 精确匹配，exact=false 子串匹配；空关键词自动跳过）。
[[nodiscard]] inline std::optional<OcrHit> find_ocr_any(
    std::span<const OcrHit> hits,
    std::span<const std::string_view> keywords,
    bool exact = false) {
    return detail::find_ocr_any_impl(hits, keywords, exact);
}

[[nodiscard]] inline std::optional<OcrHit> find_ocr_any(
    std::span<const OcrHit> hits,
    std::initializer_list<std::string_view> keywords,
    bool exact = false) {
    return detail::find_ocr_any_impl(
        hits,
        std::span<const std::string_view>(keywords.begin(), keywords.size()),
        exact);
}

[[nodiscard]] inline std::optional<OcrHit> find_ocr_any(
    std::span<const OcrHit> hits,
    const std::vector<std::string>& keywords,
    bool exact = false) {
    return detail::find_ocr_any_impl(hits, keywords, exact);
}

// 统一只读 ROI OCR（无缓存直调版）：边界显式返回 Result 错误码，绝不吞异常。
template <OcrProviderLike Provider>
[[nodiscard]] inline Result<std::vector<OcrHit>> ocr_roi(Provider& ocr,
                                                         const ImageView& frame,
                                                         const Rect& roi) {
    if (frame.empty()) {
        return Result<std::vector<OcrHit>>::failure(
            ErrorCode::PerceptionEmptyFrame,
            "ocr_roi: frame is empty");
    }
    if (roi.empty()) {
        return Result<std::vector<OcrHit>>::failure(
            ErrorCode::PerceptionOcrFailed,
            "ocr_roi: roi is empty");
    }
    const Rect clamped = roi.clamped(frame.width(), frame.height());
    if (clamped.empty()) {
        return Result<std::vector<OcrHit>>::failure(
            ErrorCode::PerceptionOcrFailed,
            "ocr_roi: roi is out of frame bounds");
    }
    return Result<std::vector<OcrHit>>::success(ocr.recognize(frame, clamped));
}

template <OcrProviderLike Provider>
[[nodiscard]] inline Result<std::vector<OcrHit>> ocr_roi(Provider& ocr,
                                                         const ImageView& frame,
                                                         const Rect& roi,
                                                         const OcrOptions& options) {
    if (frame.empty()) {
        return Result<std::vector<OcrHit>>::failure(
            ErrorCode::PerceptionEmptyFrame,
            "ocr_roi: frame is empty");
    }
    if (roi.empty()) {
        return Result<std::vector<OcrHit>>::failure(
            ErrorCode::PerceptionOcrFailed,
            "ocr_roi: roi is empty");
    }
    const Rect clamped = roi.clamped(frame.width(), frame.height());
    if (clamped.empty()) {
        return Result<std::vector<OcrHit>>::failure(
            ErrorCode::PerceptionOcrFailed,
            "ocr_roi: roi is out of frame bounds");
    }
    if constexpr (OcrOptionsProviderLike<Provider>) {
        return Result<std::vector<OcrHit>>::success(ocr.recognize(frame, clamped, options));
    } else {
        (void)options;
        return Result<std::vector<OcrHit>>::success(ocr.recognize(frame, clamped));
    }
}

template <OcrProviderLike Provider>
[[nodiscard]] inline Result<std::vector<OcrHit>> ocr_roi(Provider* ocr,
                                                         const ImageView& frame,
                                                         const Rect& roi,
                                                         const OcrOptions& options) {
    if (ocr == nullptr) {
        return Result<std::vector<OcrHit>>::failure(
            ErrorCode::EnvRuntimeUnavailable,
            "ocr_roi: ocr provider is null");
    }
    return ocr_roi(*ocr, frame, roi, options);
}

template <OcrProviderLike Provider>
[[nodiscard]] inline Result<std::vector<OcrHit>> ocr_roi(Provider* ocr,
                                                         const ImageView& frame,
                                                         const Rect& roi) {
    if (ocr == nullptr) {
        return Result<std::vector<OcrHit>>::failure(
            ErrorCode::EnvRuntimeUnavailable,
            "ocr_roi: ocr provider is null");
    }
    return ocr_roi(*ocr, frame, roi);
}

// 联动 FramePerception 的单帧缓存版 ROI OCR：同帧同 ROI/近邻 ROI 直接复用缓存，避免重复识别。
template <typename Cache, OcrProviderLike Provider>
    requires OcrCacheLike<Cache, Provider>
[[nodiscard]] inline Result<std::vector<OcrHit>> ocr_roi(Cache& perception,
                                                         Provider& ocr,
                                                         const Rect& roi,
                                                         int tolerance_px = 0) {
    return perception.get_ocr_roi(ocr, roi, tolerance_px);
}

template <typename Cache, OcrProviderLike Provider>
    requires OcrCacheLike<Cache, Provider>
[[nodiscard]] inline Result<std::vector<OcrHit>> ocr_roi(Cache& perception,
                                                         Provider* ocr,
                                                         const Rect& roi,
                                                         int tolerance_px = 0) {
    if (ocr == nullptr) {
        return Result<std::vector<OcrHit>>::failure(
            ErrorCode::EnvRuntimeUnavailable,
            "ocr_roi: ocr provider is null");
    }
    return perception.get_ocr_roi(*ocr, roi, tolerance_px);
}

// 直调版 ROI 关键词查找：保留显式错误传播，供调用方区分「OCR 不可用/空帧」与「未命中关键词」。
template <OcrProviderLike Provider>
[[nodiscard]] inline Result<std::optional<OcrHit>> find_ocr_roi(
    Provider& ocr,
    const ImageView& frame,
    const Rect& roi,
    std::span<const std::string_view> keywords,
    bool exact = false) {
    auto hits = ocr_roi(ocr, frame, roi);
    if (!hits.ok()) {
        return Result<std::optional<OcrHit>>::failure(hits.code, std::move(hits.error));
    }
    return Result<std::optional<OcrHit>>::success(find_ocr_any(hits.value, keywords, exact));
}

template <OcrProviderLike Provider>
[[nodiscard]] inline Result<std::optional<OcrHit>> find_ocr_roi(
    Provider& ocr,
    const ImageView& frame,
    const Rect& roi,
    std::initializer_list<std::string_view> keywords,
    bool exact = false) {
    return find_ocr_roi(
        ocr,
        frame,
        roi,
        std::span<const std::string_view>(keywords.begin(), keywords.size()),
        exact);
}

template <OcrProviderLike Provider>
[[nodiscard]] inline Result<std::optional<OcrHit>> find_ocr_roi(
    Provider* ocr,
    const ImageView& frame,
    const Rect& roi,
    std::initializer_list<std::string_view> keywords,
    bool exact = false) {
    if (ocr == nullptr) {
        return Result<std::optional<OcrHit>>::failure(
            ErrorCode::EnvRuntimeUnavailable,
            "find_ocr_roi: ocr provider is null");
    }
    return find_ocr_roi(*ocr, frame, roi, keywords, exact);
}

// 联动 FramePerception 的单帧缓存版 ROI 关键词查找。
template <typename Cache, OcrProviderLike Provider>
    requires OcrCacheLike<Cache, Provider>
[[nodiscard]] inline Result<std::optional<OcrHit>> find_ocr_roi(
    Cache& perception,
    Provider& ocr,
    const Rect& roi,
    std::span<const std::string_view> keywords,
    bool exact = false,
    int tolerance_px = 0) {
    auto hits = perception.get_ocr_roi(ocr, roi, tolerance_px);
    if (!hits.ok()) {
        return Result<std::optional<OcrHit>>::failure(hits.code, std::move(hits.error));
    }
    return Result<std::optional<OcrHit>>::success(find_ocr_any(hits.value, keywords, exact));
}

template <typename Cache, OcrProviderLike Provider>
    requires OcrCacheLike<Cache, Provider>
[[nodiscard]] inline Result<std::optional<OcrHit>> find_ocr_roi(
    Cache& perception,
    Provider& ocr,
    const Rect& roi,
    std::initializer_list<std::string_view> keywords,
    bool exact = false,
    int tolerance_px = 0) {
    return find_ocr_roi(
        perception,
        ocr,
        roi,
        std::span<const std::string_view>(keywords.begin(), keywords.size()),
        exact,
        tolerance_px);
}

template <typename Cache, OcrProviderLike Provider>
    requires OcrCacheLike<Cache, Provider>
[[nodiscard]] inline Result<std::optional<OcrHit>> find_ocr_roi(
    Cache& perception,
    Provider* ocr,
    const Rect& roi,
    std::initializer_list<std::string_view> keywords,
    bool exact = false,
    int tolerance_px = 0) {
    if (ocr == nullptr) {
        return Result<std::optional<OcrHit>>::failure(
            ErrorCode::EnvRuntimeUnavailable,
            "find_ocr_roi: ocr provider is null");
    }
    return find_ocr_roi(perception, *ocr, roi, keywords, exact, tolerance_px);
}

// 联动 FramePerception 的单帧缓存版严格短按钮查找。
template <typename Cache, OcrProviderLike Provider>
    requires OcrCacheLike<Cache, Provider>
[[nodiscard]] inline Result<std::optional<OcrHit>> find_ocr_button_label_roi(
    Cache& perception,
    Provider& ocr,
    const Rect& roi,
    std::initializer_list<std::string_view> keywords,
    std::size_t max_extra_codepoints = 0,
    int tolerance_px = 0) {
    auto hits = perception.get_ocr_roi(ocr, roi, tolerance_px);
    if (!hits.ok()) {
        return Result<std::optional<OcrHit>>::failure(hits.code, std::move(hits.error));
    }
    return Result<std::optional<OcrHit>>::success(
        find_ocr_button_label(hits.value, keywords, max_extra_codepoints));
}

template <typename Cache, OcrProviderLike Provider>
    requires OcrCacheLike<Cache, Provider>
[[nodiscard]] inline Result<std::optional<OcrHit>> find_ocr_button_label_roi(
    Cache& perception,
    Provider* ocr,
    const Rect& roi,
    std::initializer_list<std::string_view> keywords,
    std::size_t max_extra_codepoints = 0,
    int tolerance_px = 0) {
    if (ocr == nullptr) {
        return Result<std::optional<OcrHit>>::failure(
            ErrorCode::EnvRuntimeUnavailable,
            "find_ocr_button_label_roi: ocr provider is null");
    }
    return find_ocr_button_label_roi(perception, *ocr, roi, keywords, max_extra_codepoints, tolerance_px);
}

} // namespace petit::perception
