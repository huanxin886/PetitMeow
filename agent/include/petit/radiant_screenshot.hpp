#pragma once

#include <filesystem>
#include <string>
#include <string_view>

#include "petit/image.hpp"
#include "petit/types.hpp"

namespace petit {

struct TaskContext;

// 焕彩鱼获自动截图配置（对齐上游 PR #490，覆盖鱼塘/海钓/河钓/定点）。
struct RadiantScreenshotConfig {
    bool enabled = false;    // auto_radiant_screenshot，默认关闭
    std::string dir;         // radiant_screenshot_dir，留空使用默认 overrides/fishing_screenshots
    bool mask_uid = true;    // radiant_screenshot_mask_uid，默认开启右下角 UID 遮挡
};

struct RadiantScreenshotSaveResult {
    bool attempted = false;
    bool saved = false;
    std::filesystem::path path;
    std::string error;
};

// 路径安全合规校验：允许留空；拒绝控制字符、非法字符、路径遍历 (`..`) 与系统敏感目录。
bool is_safe_radiant_screenshot_dir_spec(std::string_view raw_dir);

// 解析并校验焕彩鱼获截图保存目录（默认 <base>/overrides/fishing_screenshots）。
Result<std::filesystem::path> resolve_radiant_screenshot_dir(const TaskContext& ctx,
                                                             std::string_view configured_dir);

// 涂黑图像右下角 UID 区域（1280x720 基准 x=1010..1280, y=675..720，兼容任意分辨率缩放）。
void mask_bottom_right_uid(Image& img);

// 当 cfg.enabled 为真时，以防覆盖唯一命名原子保存焕彩鱼获 PNG 截图；失败仅记日志绝不中断钓鱼。
RadiantScreenshotSaveResult save_radiant_catch_screenshot(TaskContext& ctx,
                                                          const RadiantScreenshotConfig& cfg,
                                                          const ImageView& primary_frame,
                                                          const ImageView& fallback_frame = {},
                                                          std::string_view fish_name = {},
                                                          std::string_view mode_tag = {});

} // namespace petit
