#pragma once

#include <optional>
#include <string>
#include <string_view>
#include <vector>

#include "petit/image.hpp"
#include "petit/json_lite.hpp"
#include "petit/tasks.hpp"

namespace petit {

enum class MeteorFilter {
    All,
    Flying,
    Drifting,
};

enum class MeteorKind {
    Flying,
    Drifting,
};

struct OpenMeteorsConfig {
    MeteorFilter meteor_types = MeteorFilter::All;
    int max_open = 0;  // 0 表示不设用户上限（仍受 kHardMaxOpen = 500 保护）

    static constexpr int kHardMaxOpen = 500;

    static MeteorFilter parse_meteor_types(std::string_view raw);
    static int parse_max_open(int raw);
    static OpenMeteorsConfig from_json(const JsonValue& p);
};

struct MeteorCandidate {
    MeteorKind kind = MeteorKind::Flying;
    Point center{};
    double score = 0.0;
};

struct OpenMeteorsResult {
    bool succeeded = false;
    int opened_flying = 0;
    int opened_drifting = 0;
    std::string stop_reason;
    std::string message;

    int total_opened() const { return opened_flying + opened_drifting; }
};

// Stage 1: 在背包网格内执行飞流星/漂流星双模板 WTA + NMS + 行主序检测。
std::vector<MeteorCandidate> detect_meteors(
    const ImageView& frame_bgr,
    const ImageView* flying_tpl,
    const ImageView* drifting_tpl,
    MeteorFilter filter = MeteorFilter::All,
    double scale_x = 1.0,
    double scale_y = 1.0,
    double threshold = 0.80);

// Stage 2: 物品详情气泡标题严格 OCR 校验（飞流星 / 漂流星）。
std::optional<MeteorKind> classify_meteor_detail_title(const std::vector<OcrHit>& hits);

// 阻塞弹窗检测（背包已满 / 空间不足 / 无法打开）。
bool has_meteor_blocking_prompt(const std::vector<OcrHit>& hits);

// 对比滚动前后网格区域差异，判断翻页是否实际移动。
bool bag_grid_changed(const ImageView& before_bgr,
                      const ImageView& after_bgr,
                      const Rect& grid_roi);

// 在 TaskContext 上执行完整自动打开流星流程。
OpenMeteorsResult run_open_meteors(
    TaskContext& ctx,
    const OpenMeteorsConfig& cfg,
    const Image* flying_tpl_override = nullptr,
    const Image* drifting_tpl_override = nullptr);

}  // namespace petit
