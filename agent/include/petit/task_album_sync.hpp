#pragma once

#include <cstddef>
#include <cstdint>
#include <optional>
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

// 每页签单格原图裁剪上限与安全边界（对齐上游 PR #1917：不保存整屏调试截图，严格限制单格 JPEG 体积）
inline constexpr std::size_t kAlbumMaxCropsPerTab = 32;
inline constexpr std::size_t kAlbumCropMaxBytes = 24u * 1024u;
inline constexpr int kAlbumCropMaxDim = 128;

// 单格原图纠错载荷（仅裁剪卡片自身区域，经魔数与体积校验后以 Base64 随同步报告上报）
struct AlbumReviewCrop {
    std::string tab;
    std::string raw_text;
    std::string suggested_name;
    bool guessed = false;
    bool low_confidence = false;
    bool has_max_badge = false;
    int width = 0;
    int height = 0;
    std::string jpeg_base64;
};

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
    // 是否在扫描水生/陆地/海岸生物页签时检查名称上方棕色笔刷金字 MAX（对齐上游 PR #1917，默认开启）
    bool check_radiant = true;
    // 各生物分类本地已知进度（键为 fish/insect/shore），对齐上游 #752 跳过未变化分类
    std::unordered_map<std::string, AlbumLocalCount> local_counts;

    static AlbumSyncConfig from_json(std::string_view json_text);
};

// 单个页签的图鉴扫描遥测（对齐上游 PR #1683 安全过期清理契约与 PR #1917 焕彩/单格原图纠错契约）
struct AlbumTabTelemetry {
    std::string category;
    // 标题栏解析出的已收集数与总数；-1 表示未解析到或存在多比例歧义
    int count = -1;
    int total = -1;
    // 本页是否存在 1 字编辑距离或模糊猜测匹配
    bool guessed = false;
    std::vector<std::string> names;
    // 本页签检测到棕色笔刷金字 MAX 的焕彩生物规范名
    std::vector<std::string> radiant_names;
    // 本页签未命中/低置信/疑似误读单格裁剪图（每页签最多 kAlbumMaxCropsPerTab=32 张）
    std::vector<AlbumReviewCrop> unmatched_crops;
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
    std::vector<std::string> radiant_species;
    std::vector<std::string> unmatched_names;
    std::vector<AlbumReviewCrop> unmatched_crops;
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

// PR #1939：万象图鉴单格多帧观测（名称与同帧 MAX 徽标成对绑定）。
struct AlbumCellObservation {
    std::string resolved_name; // 空表示本帧未读出确定名称
    bool guessed = false;      // 模糊猜测名称不得用于自动采信 MAX
    bool low_confidence = false;
    bool has_max_badge = false;
};

struct AlbumCellAgreedResult {
    std::string name;         // 严格一致时为确定规范名；多帧名称冲突时置空（未知）
    bool conflict = false;    // 不同帧读出不同非空名称时为 true（严禁少数服从多数）
    bool radiant_max = false; // 仅当存在同帧「精确非猜测名称 == 最终一致名」且 has_max_badge==true 时为 true
    bool guessed = false;
};

// PR #1939 严格多帧一致协议 + 万象 MAX 同帧成对采信：
// 1) 不同帧读出不同非空名称时严格判冲突并置未知（禁止少数服从多数误判）；
// 2) MAX 徽标必须与同一帧的精确非猜测名称成对采信，绝不跨不同名称或无名帧迁移 MAX 证据。
[[nodiscard]] AlbumCellAgreedResult reconcile_album_cell_observations(
    const std::vector<AlbumCellObservation>& observations);

// 对齐上游 PR #1917：仅检查生物名称上方「棕色笔刷包围掩膜」内部的金字 MAX 徽标，
// 避免金色底盘干扰导致漏识或误判。
bool is_album_creature_radiant_max(const ImageView& frame_bgr,
                                   const Rect& text_box,
                                   const CoordMapper& mapper);

// 校验单格裁剪 JPEG 字节流（魔数 SOI FF D8 FF、尾标 EOI FF D9 与长度上限 kAlbumCropMaxBytes）。
bool validate_album_jpeg_bytes(const std::vector<std::uint8_t>& bytes) noexcept;

// 将单格 BGR 图像编码为标准 Baseline JPEG（无外部库依赖，供单格原图纠错使用）。
std::vector<std::uint8_t> encode_bgr_to_baseline_jpeg(const ImageView& bgr, int quality = 68);

// 标准 RFC 4648 Base64 编码（无换行）。
std::string base64_encode_bytes(const std::uint8_t* data, std::size_t len);

// 从帧中严格按单格范围裁剪并编码校验为 AlbumReviewCrop（严禁截整屏或触碰右下角 UID 区）。
std::optional<AlbumReviewCrop> build_album_review_crop(const ImageView& frame_bgr,
                                                       const Rect& text_box,
                                                       const CoordMapper& mapper,
                                                       std::string_view tab,
                                                       std::string_view raw_text,
                                                       std::string_view suggested_name,
                                                       bool guessed,
                                                       bool low_confidence,
                                                       bool has_max_badge);

// 执行万象收藏全图鉴同步（支持全六大类、左侧可滚动子分类栏、黑白解锁判别、断点续扫与奖励弹窗清理）
AlbumSyncResult run_album_sync(TaskContext& ctx,
                               const AlbumSyncConfig& cfg,
                               const HarvestCatalog* injected_catalog = nullptr);

} // namespace petit
