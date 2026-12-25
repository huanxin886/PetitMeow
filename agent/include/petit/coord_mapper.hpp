#pragma once

#include <filesystem>
#include <map>
#include <optional>
#include <string>
#include <string_view>
#include <vector>

#include "petit/types.hpp"

namespace petit {

class ImageView;
class ResourceResolver;

enum class Anchor {
    TopLeft,
    TopCenter,
    TopRight,
    CenterLeft,
    Center,
    CenterRight,
    BottomLeft,
    BottomCenter,
    BottomRight,
};

struct PointSpec {
    Anchor anchor = Anchor::Center;
    double dx = 0.0;
    double dy = 0.0;
};

struct RoiSpec {
    Anchor anchor = Anchor::Center;
    double x = 0.0;
    double y = 0.0;
    double w = 0.0;
    double h = 0.0;
};

// 安全区九宫格 MatchHeight (refHeight = 720.0) 坐标映射器。
// 遵循共享契约 #5：1280x720 + safe_insets=(0,0,0,0) 下像素级一致。
class CoordMapper {
public:
    static constexpr double kDefaultRefHeight = 720.0;

    CoordMapper(int frame_width = 1280, int frame_height = 720, Insets safe_insets = {});

    void reset_defaults();
    void update_frame_geometry(int frame_width, int frame_height, Insets safe_insets);

    // 解析环境变量 PETIT_SAFE_INSETS ("left,top,right,bottom")。
    static Result<Insets> parse_safe_insets(std::string_view text);
    // 将物理主屏安全区按参考短边高度等比缩放到当前截屏帧短边，避免 1264p 物理安全区直接扣在 720p 帧上。
    // ref_short_side <= 0 或与当前帧短边一致时原样返回。
    static Insets scale_safe_insets(Insets raw, int frame_width, int frame_height, int ref_short_side);
    // 判断画面中央核心区域是否存在有效可见内容（用于拦截虚拟屏 blankIfVacant / 启动黑屏首帧）。
    static bool has_visible_central_content(const ImageView& frame_bgr);
    // 自动检测超宽屏（如 1600x720 / 2400x1080）两侧纯黑 pillarbox 边条并合并入 base insets，
    // 采样 y∈[14%..86%] 自动避开右上悬浮窗关闭 × 与底部手势条，使 16:9 游戏视口精确对齐 UI 锚点。
    static Insets detect_pillarbox_insets(const ImageView& frame_bgr, Insets base = {});
    static std::optional<Anchor> parse_anchor(std::string_view name);
    static const char* anchor_to_string(Anchor anchor);
    // 围绕安全区底边做竖向比例缩放（用于 16:10 / 4:3 等窄于 16:9 画面下的底部对话气泡与上钩 OCR ROI 适配）。
    static Rect scale_bottom_anchored_roi(const Rect& roi,
                                          int bottom_edge_y,
                                          int frame_h,
                                          double vertical_scale,
                                          int pad_y = 0);

    // 从 JSON 字符串增量覆写 points / rois / refHeight（未声明槽位保留下层默认值）。
    Result<bool> apply_profile_json(std::string_view json_text);
    Result<bool> apply_profile_file(const std::filesystem::path& path);

    // 按优先级依次加载：resource/presets/default_anchors.json -> <w>x<h>.json ->
    // overrides/profiles/default.json -> overrides/profiles/<w>x<h>.json。
    // 返回实际成功加载的文件路径列表；若文件存在但 JSON 非法则返回错误。
    Result<std::vector<std::filesystem::path>> load_profiles(const ResourceResolver& resolver);

    int frame_width() const { return frame_width_; }
    int frame_height() const { return frame_height_; }
    Insets safe_insets() const { return safe_insets_; }
    Rect safe_rect() const { return safe_rect_; }
    double ref_height() const { return ref_height_; }
    double profile_ref_height() const { return profile_ref_height_; }
    double scale() const { return scale_; }
    // 窄宽高比竖向缩放因子：16:9 及更宽屏（19.5:9 / 20:9 / 21:9）恒为 1.0，16:10 平板为 0.9。
    double vertical_scale() const;

    Point map_point(const PointSpec& spec) const;
    Rect map_roi(const RoiSpec& spec) const;

    Point point(std::string_view slot) const;
    // 安全点位查询：未知槽位记录 WARN 并返回 nullopt，杜绝静默返回 (0,0) 造成左上角误点。
    [[nodiscard]] std::optional<Point> try_point(std::string_view slot) const;
    // 抛竿单指瞄准摇杆真实圆心（#712 196 点实测 720P=(1132,526) / 1080P=(1698,789)）：
    // 用户自定义校准配置（cast_stick_center 或非遗留预设值的 cast_button）始终保持最高优先级。
    Point cast_stick_center() const;
    // 仅当 vertical_scale() < 1.0 且槽位为底部锚定时围绕安全区底边缩放 y；16:9 / 超宽屏原样返回 point(slot)。
    Point bottom_anchored_point(std::string_view slot) const;
    Rect roi(std::string_view slot) const;
    // 仅当 vertical_scale() < 1.0 时按底边锚定缩放并施加 pad_y_720；16:9 / 超宽屏原样返回 roi(slot)。
    Rect bottom_anchored_roi(std::string_view slot, int pad_y_720 = 0) const;

    bool has_point(std::string_view slot) const;
    bool has_roi(std::string_view slot) const;

    void set_point_spec(std::string slot, PointSpec spec);
    void set_roi_spec(std::string slot, RoiSpec spec);

    const std::map<std::string, PointSpec, std::less<>>& points() const { return points_; }
    const std::map<std::string, RoiSpec, std::less<>>& rois() const { return rois_; }

    // 720p 基准坐标系直接映射便捷方法（从 task_internal.hpp 收拢，供各视觉/任务模块复用）。
    Rect map_720(double x, double y, double w, double h) const {
        return map_roi({Anchor::TopLeft, x, y, w, h});
    }

    Point map_pt_720(double x, double y) const {
        return map_point({Anchor::TopLeft, x, y});
    }

    // 帧像素与 720p 基准坐标系之间的无状态尺度换算（自动以 safe_rect 原点与 scale 对齐）。
    double to_720_x(double frame_x) const noexcept {
        const double inv = (scale_ > 1e-6) ? (1.0 / scale_) : 1.0;
        return (frame_x - static_cast<double>(safe_rect_.x)) * inv;
    }

    double to_720_y(double frame_y) const noexcept {
        const double inv = (scale_ > 1e-6) ? (1.0 / scale_) : 1.0;
        return (frame_y - static_cast<double>(safe_rect_.y)) * inv;
    }

    double from_720_len(double len_720) const noexcept {
        return len_720 * scale_;
    }

    double to_720_len(double len_frame) const noexcept {
        return (scale_ > 1e-6) ? (len_frame / scale_) : len_frame;
    }

private:
    void recompute_safe_rect();
    std::pair<double, double> anchor_origin(Anchor anchor) const;

    int frame_width_ = 1280;
    int frame_height_ = 720;
    Insets safe_insets_{};
    Rect safe_rect_{0, 0, 1280, 720};
    double ref_height_ = kDefaultRefHeight;
    double profile_ref_height_ = kDefaultRefHeight;
    double scale_ = 1.0;

    std::map<std::string, PointSpec, std::less<>> points_;
    std::map<std::string, RoiSpec, std::less<>> rois_;
    bool custom_cast_stick_center_ = false;
    bool custom_cast_button_ = false;
};

// 动作会话延迟几何稳定器：当首帧为全黑/近黑屏（如虚拟屏 blankIfVacant）时先保持安全基线，
// 收到首张含中央可见内容的有效帧后一次性重测黑边并更新 CoordMapper，避免整场动作锁死假黑边偏移。
struct ViewportGeometrySettler {
    Insets base_safe_insets{};
    int ref_short_side = 0;
    bool settled = false;

    bool observe_frame(const ImageView& frame_bgr,
                       CoordMapper& mapper,
                       bool* out_size_changed = nullptr,
                       bool* out_scale_changed = nullptr);
};

} // namespace petit
