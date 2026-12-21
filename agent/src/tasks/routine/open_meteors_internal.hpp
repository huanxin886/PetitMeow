#pragma once

#include <initializer_list>
#include <optional>
#include <string>
#include <string_view>
#include <vector>

#include "petit/task_open_meteors.hpp"

namespace petit::open_meteors_detail {

inline constexpr double kDefaultMatchThreshold = 0.80;
inline constexpr double kSingleTemplateThreshold = 0.85;
inline constexpr int kBaseNmsRadius = 28;
inline constexpr int kBaseRowBucket = 30;
inline constexpr int kMaxScrollPages = 12;
inline constexpr int kMaxConsecutiveOpenFailures = 4;
inline constexpr double kPostcardTimeoutS = 8.0;
inline constexpr double kOpenRetryAfterS = 1.8;
inline constexpr double kReturnBagTimeoutS = 4.5;

// 上游 #1195 1280x720 参考坐标系下的 ROI 与交互锚点。
inline constexpr Rect kBagHudEntryRoi{1060, 0, 220, 110};
inline constexpr Rect kBagHeaderRoi{840, 0, 270, 82};
inline constexpr Rect kBagFooterRoi{840, 625, 360, 95};
inline constexpr Rect kBagMealPackRoi{0, 620, 280, 100};
inline constexpr Rect kBagGridRoi{870, 50, 325, 615};
inline constexpr Rect kDetailTitleRoi{560, 175, 320, 165};
inline constexpr Rect kDetailOpenBtnRoi{560, 395, 340, 150};
inline constexpr Rect kPostcardClaimBtnRoi{450, 515, 380, 145};
inline constexpr Rect kBlockingPromptRoi{300, 100, 680, 460};
inline constexpr Rect kBlockingConfirmRoi{380, 340, 520, 240};

inline constexpr Point kBagHudFallbackPt{1210, 56};
inline constexpr Point kBagConsumablesTabPt{1222, 216};
inline constexpr Point kBagCloseXPt{1222, 30};
inline constexpr Point kBagSwipeDownStart{1030, 540};
inline constexpr Point kBagSwipeDownEnd{1030, 220};
inline constexpr Point kSafeEmptyPt{640, 120};

const char* meteor_kind_cn(MeteorKind k) noexcept;
bool kind_allowed(MeteorKind k, MeteorFilter filter) noexcept;
Rect scale_rect_ref(const Rect& r, double sx, double sy, int frame_w, int frame_h);
Point scale_point_ref(const Point& p, double sx, double sy, int frame_w, int frame_h);
void compute_frame_scales(const ImageView& frame, double& out_sx, double& out_sy);
std::string normalize_ocr_text(std::string_view raw);
bool contains_any_keyword(const std::vector<OcrHit>& hits, std::initializer_list<std::string_view> kws);
std::optional<OcrHit> find_action_button(
    const std::vector<OcrHit>& hits,
    std::string_view target,
    std::initializer_list<std::string_view> forbid = {});

}  // namespace petit::open_meteors_detail
