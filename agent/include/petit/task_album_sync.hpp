#pragma once

#include <string>
#include <string_view>
#include <utility>
#include <vector>

#include "petit/coord_mapper.hpp"
#include "petit/harvest_catalog.hpp"
#include "petit/image.hpp"
#include "petit/tasks.hpp"

namespace petit {

// 万象收藏图鉴进度同步配置（对齐上游 #717 / #748）
struct AlbumSyncConfig {
    // 扫描大类顺序：默认水生(fish) -> 陆地(insect) -> 海岸(shore)
    std::vector<std::string> categories = {"fish", "insect", "shore"};
    // 翻页速度档位 0(最慢最稳) .. 3(最快)，默认 1
    int speed = 1;
    // 单大类最大翻页上限，防止死循环
    int max_pages_per_category = 24;
    // 连续静止帧判底阈值
    int boundary_repeats = 2;
    // 同步完成后是否覆写本地手工标记（默认 false 增量合并）
    bool overwrite = false;
    // 断点续扫起点（非空时跳过前置大类，避免重翻已扫页面）
    std::string resume_category;
    int resume_page = 0;
    // 是否在扫描前自动校验/导航至「万象收藏 -> 生物」页面（默认开启）
    bool verify_entry = true;

    static AlbumSyncConfig from_json(std::string_view json_text);
};

// 图鉴同步任务汇总结果
struct AlbumSyncResult {
    bool ok = false;
    bool stopped = false;
    int categories_scanned = 0;
    int pages_scanned = 0;
    int popups_dismissed = 0;
    std::vector<std::string> scanned_categories;
    std::vector<std::string> collected_names;
    std::string message;
};

// 坐标辅助（全部经 CoordMapper 锚点映射，零硬编码像素）
Point album_category_tab_point(const CoordMapper& mapper, std::string_view category);
Rect album_grid_ocr_roi(const CoordMapper& mapper);
Point album_reward_dismiss_point(const CoordMapper& mapper);
Point album_creature_card_point(const CoordMapper& mapper);
std::pair<Point, Point> album_swipe_down_points(const CoordMapper& mapper, double dist_720);
std::pair<Point, Point> album_scroll_top_points(const CoordMapper& mapper);

// 计算相邻两帧在图鉴网格区的平均像素变化量（用于翻页触底判定）
double album_grid_frame_delta(const ImageView& prev_bgr, const ImageView& curr_bgr);

// 执行万象收藏生物图鉴同步（支持断点续扫、触底检测、奖励弹窗清理与进度指标上报）
AlbumSyncResult run_album_sync(TaskContext& ctx,
                               const AlbumSyncConfig& cfg,
                               const HarvestCatalog* injected_catalog = nullptr);

} // namespace petit
