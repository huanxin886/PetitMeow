#pragma once

#include <string>
#include <string_view>
#include <unordered_map>
#include <utility>
#include <vector>

#include "petit/coord_mapper.hpp"
#include "petit/harvest_catalog.hpp"
#include "petit/image.hpp"
#include "petit/tasks.hpp"

namespace petit {

// 本地已缓存的图鉴分类进度（对齐上游 #752 creature_counts，仅在 owned/total 唯一匹配且非覆盖模式时跳过重扫）
struct AlbumLocalCount {
    int owned = -1;
    int total = -1;
};

// 万象收藏图鉴进度同步配置（对齐上游 #717 / #748 / #750 / #751 / #752，并扩展全大类：生物/植物/家具/服饰/菜肴/杂物）
struct AlbumSyncConfig {
    // 扫描大类顺序：默认水生(fish) -> 陆地(insect) -> 海岸(shore)；
    // JSON 中 categories="all" 会展开为全六大类（fish,insect,shore,plant,furniture,clothing,dish,misc）。
    std::vector<std::string> categories = {"fish", "insect", "shore"};
    // 翻页速度档位 0(最慢最稳) .. 3(最快)，默认 1
    int speed = 1;
    // 单子分类最大翻页上限，防止死循环
    int max_pages_per_category = 36;
    // 连续静止帧判底阈值
    int boundary_repeats = 2;
    // 同步完成后是否覆写本地手工标记（默认 false 增量合并）
    bool overwrite = false;
    // 断点续扫起点（非空时跳过前置大类，避免重翻已扫页面）
    std::string resume_category;
    int resume_page = 0;
    // 是否在扫描前自动校验/导航至「万象收藏」页面（默认开启）
    bool verify_entry = true;
    // 各生物分类本地已知进度（键为 fish/insect/shore），对齐上游 #752 跳过未变化分类
    std::unordered_map<std::string, AlbumLocalCount> local_counts;

    static AlbumSyncConfig from_json(std::string_view json_text);
};

// 单个页签的图鉴扫描遥测（对齐上游 PR #1683 安全过期清理契约）
struct AlbumTabTelemetry {
    std::string category;
    // 标题栏解析出的已收集数与总数；-1 表示未解析到或存在多比例歧义
    int count = -1;
    int total = -1;
    // 本页是否存在 1 字编辑距离或模糊猜测匹配
    bool guessed = false;
    std::vector<std::string> names;
};

// 图鉴同步任务汇总结果
struct AlbumSyncResult {
    bool ok = false;
    bool stopped = false;
    // 右下角 9 位 UID 经双帧复核一致时为 true；未确认或冲突时为 false（绝不输出明文 UID）
    bool account_certain = false;
    int categories_scanned = 0;
    int pages_scanned = 0;
    int popups_dismissed = 0;
    std::vector<std::string> scanned_categories;
    std::vector<std::string> skipped_categories;
    std::unordered_map<std::string, int> skipped_counts;
    std::unordered_map<std::string, AlbumTabTelemetry> tab_telemetry;
    std::vector<std::string> collected_names;
    std::vector<std::string> unmatched_names;
    std::string message;
};

// 对齐上游 #751：图鉴 OCR 名称繁简与鱼类形近错字归一化（仅收敛确定性映射，不猜测模糊短名）
std::string normalize_album_ocr_name(std::string_view raw, std::string_view category = {});

// 对齐上游 #752：校验顶栏 OCR 的「owned/total」是否唯一且精确匹配本地缓存（目录变更或歧义头绝不跳过）
bool album_header_matches_local_count(std::string_view header_text, const AlbumLocalCount& local);

// 坐标辅助（全部经 CoordMapper 锚点映射，零硬编码像素）
Point album_category_tab_point(const CoordMapper& mapper, std::string_view category);
Point album_major_card_point(const CoordMapper& mapper, std::string_view major_category);
Point album_back_button_point(const CoordMapper& mapper);
Rect album_grid_ocr_roi(const CoordMapper& mapper);
Point album_reward_dismiss_point(const CoordMapper& mapper);
Point album_creature_card_point(const CoordMapper& mapper);
std::pair<Point, Point> album_swipe_down_points(const CoordMapper& mapper, double dist_720);
std::pair<Point, Point> album_scroll_top_points(const CoordMapper& mapper);

// 计算相邻两帧在图鉴网格区的平均像素变化量（用于翻页触底判定）
double album_grid_frame_delta(const ImageView& prev_bgr, const ImageView& curr_bgr);

// 判定非生物图鉴卡片（家具/植物/服饰/菜肴/杂物）是否已解锁：
// 未解锁缩略图为黑白灰度（高饱和度像素占比 ≈ 0），已解锁缩略图为彩色（高饱和度像素占比明显 > 0）。
bool is_album_card_unlocked_color(const ImageView& frame_bgr,
                                  const Rect& text_box,
                                  const CoordMapper& mapper);

// 执行万象收藏全图鉴同步（支持全六大类、左侧可滚动子分类栏、黑白解锁判别、断点续扫与奖励弹窗清理）
AlbumSyncResult run_album_sync(TaskContext& ctx,
                               const AlbumSyncConfig& cfg,
                               const HarvestCatalog* injected_catalog = nullptr);

} // namespace petit
