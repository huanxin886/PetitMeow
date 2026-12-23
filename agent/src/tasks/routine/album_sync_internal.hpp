#pragma once

#include <array>
#include <string>
#include <string_view>
#include <vector>

#include "petit/common/runtime/task_profile.hpp"
#include "petit/task_album_sync.hpp"

namespace petit::album_sync_detail {

struct SpeedProfile {
    int swipe_ms;
    double settle_s;
    double swipe_dist_720;
};

inline constexpr std::array<SpeedProfile, 4> kSpeedProfiles = {{
    {650, 0.85, 200.0},
    {520, 0.60, 200.0},
    {400, 0.45, 180.0},
    {280, 0.30, 150.0},
}};

inline constexpr double kStableDeltaThreshold = 2.5;
inline constexpr double kSidebarDeltaThreshold = 3.0;
inline constexpr double kMinNameOcrScore = 0.55;
inline constexpr double kSettlePollIntervalS = 0.15;
inline constexpr int kMaxSettlePolls = 3;
inline constexpr int kMaxScrollTopSwipes = 18;
inline constexpr int kMaxSidebarScrolls = 5;

struct AlbumSyncProfile {
    double min_name_ocr_score = kMinNameOcrScore;
    double settle_poll_s = kSettlePollIntervalS;
    int max_settle_polls = kMaxSettlePolls;
    int max_scroll_top_swipes = kMaxScrollTopSwipes;
    int max_sidebar_scrolls = kMaxSidebarScrolls;
    std::vector<std::string> major_keywords = {"生物", "植物", "家具", "服饰", "菜肴", "杂物"};
    std::vector<std::string> creature_tabs = {"水生", "陆地", "海岸"};
};

inline AlbumSyncProfile load_album_sync_profile(const ResourceResolver* resolver) {
    AlbumSyncProfile ap{};
    if (resolver == nullptr) return ap;
    const auto prof = common::TaskProfile::load(resolver, "task_profiles/routine.json");
    const auto sec = prof.root().section("album_sync");
    ap.min_name_ocr_score = sec.read_double("min_name_ocr_score", kMinNameOcrScore, 0.0, 1.0);
    ap.settle_poll_s = sec.read_double("settle_poll_s", kSettlePollIntervalS, 0.02, 2.0);
    ap.max_settle_polls = sec.read_int("max_settle_polls", kMaxSettlePolls, 1, 20);
    ap.max_scroll_top_swipes = sec.read_int("max_scroll_top_swipes", kMaxScrollTopSwipes, 1, 50);
    ap.max_sidebar_scrolls = sec.read_int("max_sidebar_scrolls", kMaxSidebarScrolls, 1, 30);
    ap.major_keywords = sec.read_string_list("major_keywords", ap.major_keywords, true);
    ap.creature_tabs = sec.read_string_list("creature_tabs", ap.creature_tabs, true);
    return ap;
}

struct SubHeaderInfo {
    std::string sub_name;
    int collected = -1;
    int total = -1;
};

std::string join_delim(const std::vector<std::string>& items, char delim);
std::string canonical_category_key(std::string_view cat);
bool is_creature_sub_category(std::string_view cat);
bool is_extended_major_category(std::string_view cat);
std::string major_for_category(std::string_view cat);
const char* major_header_keyword(std::string_view major);
const char* creature_sub_header_keyword(std::string_view cat);

bool has_reward_popup_text(const std::vector<OcrHit>& hits);
Rect album_sub_header_roi(const CoordMapper& mapper);

std::vector<char32_t> decode_utf8_codepoints(std::string_view s);
std::string fold_trad_to_simp_cjk(std::string_view s);
bool is_album_ui_stopword(std::string_view norm);
bool is_valid_generic_item_name(std::string_view raw);
std::string match_album_species(const HarvestCatalog& catalog,
                                std::string_view raw_text,
                                std::string_view kind_hint);

SubHeaderInfo read_album_sub_header(TaskContext& ctx, const ImageView& fv, std::string_view major);
bool is_set_overview_sub_category(std::string_view sub_name);

void emit_album_skipped(TaskContext& ctx, std::string_view category, int owned);
void emit_album_progress(TaskContext& ctx,
                         std::string_view category,
                         int page_index,
                         const std::vector<std::string>& page_names);
void emit_album_category_done(TaskContext& ctx,
                              std::string_view major,
                              std::string_view sub_name,
                              int collected,
                              int total,
                              const std::vector<std::string>& unlocked_names,
                              bool overwrite);
void emit_album_done(TaskContext& ctx,
                     const std::vector<std::string>& all_names,
                     const std::vector<std::string>& scanned_categories,
                     const std::vector<std::string>& skipped_categories,
                     const std::vector<std::string>& unmatched_names,
                     bool overwrite);

}  // namespace petit::album_sync_detail
