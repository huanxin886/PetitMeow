#pragma once

#include <initializer_list>
#include <optional>
#include <string>
#include <string_view>
#include <vector>

#include "petit/common/runtime/task_profile.hpp"
#include "petit/task_open_meteors.hpp"

namespace petit {
class BackpackItemRecognizer;
}  // namespace petit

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

struct OpenMeteorsProfile {
    Rect hud_entry_roi = kBagHudEntryRoi;
    Rect bag_header_roi = kBagHeaderRoi;
    Rect bag_footer_roi = kBagFooterRoi;
    Rect bag_grid_roi = kBagGridRoi;
    Rect detail_open_roi = kDetailOpenBtnRoi;
    Rect postcard_claim_roi = kPostcardClaimBtnRoi;
    Rect blocking_prompt_roi = kBlockingPromptRoi;
    Point hud_fallback_pt = kBagHudFallbackPt;
    Point consumables_tab_pt = kBagConsumablesTabPt;
    Point close_x_pt = kBagCloseXPt;
    double match_thr = kDefaultMatchThreshold;
    int max_scroll_pages = kMaxScrollPages;
    int max_open_failures = kMaxConsecutiveOpenFailures;
    double postcard_timeout_s = kPostcardTimeoutS;
    std::vector<std::string> bag_tab_keywords = {"消耗品", "工具", "材料", "家具", "服饰", "图鉴"};
    std::vector<std::string> blocking_keywords = {
        "背包已满", "背包空间不足", "栏位不足", "容量已满", "空间不足", "无法打开", "已达上限",
    };
};

OpenMeteorsProfile load_open_meteors_profile(const ResourceResolver* resolver);
bool contains_any_keyword_vec(const std::vector<OcrHit>& hits, const std::vector<std::string>& kws);
std::vector<Rect> build_meteor_grid_slot_rois(
    const Rect& grid_roi_ref,
    double scale_x,
    double scale_y,
    int frame_w,
    int frame_h);

std::vector<MeteorCandidate> detect_meteors_in_grid(
    const ImageView& frame_bgr,
    const ImageView* flying_tpl,
    const ImageView* drifting_tpl,
    MeteorFilter filter,
    double scale_x,
    double scale_y,
    double threshold,
    const Rect& grid_roi_ref,
    const BackpackItemRecognizer* recognizer = nullptr);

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
