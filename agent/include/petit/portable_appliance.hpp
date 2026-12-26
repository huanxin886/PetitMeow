#pragma once

// 便携厨具自动放置与回收（上游 PR #933 移动端无键帽适配）：
// - 支持烹饪台/锅/烤箱/榨汁机/任意便携厨具的背包家具栏扫描、详情校验、绿色落点放置与 RAII 兜底回收；
// - 严格坐标红线：详情页放置按钮点击 Y 严格限制在 [438, 502]（720P 基准），严禁点击 y>=506 的「丢在地上/丢弃/销毁/Drop/Discard」按钮；
// - 全程接入 NetworkReconnectGuard 与 ctx.should_stop() 中断协作。

#include <array>
#include <functional>
#include <string>
#include <string_view>

#include "petit/coord_mapper.hpp"
#include "petit/image.hpp"
#include "petit/tasks.hpp"

namespace petit {

class BackpackItemRecognizer;

enum class ApplianceKind {
    Any = 0,
    CookingStation,
    Pot,
    Oven,
    Juicer,
};

struct PortableApplianceConfig {
    ApplianceKind target = ApplianceKind::Any;
    int max_scroll_pages = 3;
    double ui_timeout_s = 6.0;
    double place_timeout_s = 8.0;
    bool allow_already_placed = true;
    int max_reposition_attempts = 4;
    bool ignore_stop = false;  // RAII 析构回收阶段允许忽略 stop 信号，在有界超时内完成收起

    static PortableApplianceConfig from_json(std::string_view json_text);
};

struct PortableApplianceResult {
    bool ok = false;
    bool placed_from_backpack = false;
    bool already_present = false;
    std::string appliance_name;
    std::string reason;
    std::string message;
};

enum class FootprintState {
    Unknown = 0,
    GreenValid,
    RedBlocked,
};

struct FootprintEval {
    FootprintState state = FootprintState::Unknown;
    double green_ratio = 0.0;
    double red_ratio = 0.0;
};

namespace portable_appliance_rois {
// 1280x720 基准 ROI 与点击坐标（对齐上游 #933 portable_appliance.py）。
inline constexpr Rect kBackpackHeaderRoi720{890, 5, 220, 62};
inline constexpr Point kBackpackFurnitureTab720{1221, 447};
inline constexpr std::array<int, 4> kBackpackGridXs720{932, 1002, 1073, 1143};
inline constexpr std::array<int, 8> kBackpackGridYs720{100, 170, 240, 310, 380, 450, 520, 590};
inline constexpr Rect kDetailTitleRoi720{600, 195, 260, 75};
inline constexpr Rect kPlaceBtnRoi720{635, 438, 235, 64};  // 底边 502，严格避开 y=506 的「丢在地上」
inline constexpr int kPlaceMinSafeY720 = 438;
inline constexpr int kPlaceMaxSafeY720 = 502;  // HARD GUARD: 「丢在地上」按钮从 y=506 开始
inline constexpr Rect kPreviewFootprintRoi720{480, 290, 300, 120};
inline constexpr double kFootprintMinRatio = 0.02;
inline constexpr Rect kInteractPromptRoi720{740, 340, 260, 140};
inline constexpr Point kPlaceConfirmBtn720{1090, 600};
inline constexpr Point kBackpackOpenBtn720{1190, 118};
inline constexpr Point kBackpackCloseBtn720{1220, 52};
inline constexpr Point kInteractBtn720{840, 420};
inline constexpr Point kStowBtn720{1090, 520};
inline constexpr Rect kStowBtnRoi720{950, 430, 290, 180};
}  // namespace portable_appliance_rois

// ---- 纯函数识别与安全护栏（供生产逻辑与离线单测共用） ----

ApplianceKind parse_appliance_kind(std::string_view raw);
std::string_view appliance_kind_name(ApplianceKind kind);

// 严禁点击的破坏性按钮关键词（中/繁/英）。
bool is_forbidden_drop_text(std::string_view text);

// 放置/摆放按钮关键词（中/繁/英，且必先通过 !is_forbidden_drop_text 校验）。
bool is_place_action_text(std::string_view text);

// 收起/收回便携厨具关键词（中/繁/英）。
bool is_stow_action_text(std::string_view text);

// 判断背包详情标题是否匹配目标便携厨具类型。
bool matches_appliance_name(std::string_view title, ApplianceKind target);

// 720P 放置按钮点击纵坐标安全红线校验（拒绝 y > 502，防止误触「丢在地上」）。
bool is_safe_place_click_y720(int y720);

// 在预览落地 ROI 中使用 HSV 绿色/红色像素占比判定当前站位是否允许放置便携厨具。
FootprintEval classify_preview_footprint(const ImageView& frame_bgr, const CoordMapper& mapper);

// 检测背包 4x8 网格指定格位是否放有物品（排除空白浅底格）。
bool is_backpack_slot_occupied(const ImageView& frame_bgr,
                               const CoordMapper& mapper,
                               int col,
                               int row);

// 计算 4x8 背包网格指定格位以图标中心为基准的 66x66 无畸变正方形裁剪框。
Rect portable_appliance_slot_crop_rect(const CoordMapper& mapper,
                                       int col,
                                       int row,
                                       int frame_w,
                                       int frame_h) noexcept;

// ---- 运行时主入口与 RAII 兜底回收 ----

PortableApplianceResult deploy_portable_appliance(
    TaskContext& ctx,
    const PortableApplianceConfig& cfg = {},
    const BackpackItemRecognizer* recognizer_override = nullptr);

PortableApplianceResult stow_portable_appliance(TaskContext& ctx,
                                                const PortableApplianceConfig& cfg = {});

// RAII 护栏：只要本次任务从背包放置了便携厨具，无论后续做菜成功、报错还是被中止，析构时必然尝试收回。
class ScopedPortableAppliance {
public:
    ScopedPortableAppliance() = default;
    ScopedPortableAppliance(bool placed_from_backpack, std::function<void()> stow_cb)
        : armed_(placed_from_backpack && static_cast<bool>(stow_cb)),
          stow_cb_(std::move(stow_cb)) {}
    ~ScopedPortableAppliance() { release(); }

    ScopedPortableAppliance(ScopedPortableAppliance&& other) noexcept
        : armed_(other.armed_), stow_cb_(std::move(other.stow_cb_)) {
        other.armed_ = false;
    }
    ScopedPortableAppliance& operator=(ScopedPortableAppliance&& other) noexcept {
        if (this != &other) {
            release();
            armed_ = other.armed_;
            stow_cb_ = std::move(other.stow_cb_);
            other.armed_ = false;
        }
        return *this;
    }
    ScopedPortableAppliance(const ScopedPortableAppliance&) = delete;
    ScopedPortableAppliance& operator=(const ScopedPortableAppliance&) = delete;

    void release() {
        if (armed_ && stow_cb_) {
            armed_ = false;
            // 析构/RAII 收口路径绝不允许异常逃逸导致 std::terminate。
            try {
                stow_cb_();
            } catch (...) {
            }
        }
    }

    void dismiss() noexcept { armed_ = false; }
    bool armed() const noexcept { return armed_; }

private:
    bool armed_ = false;
    std::function<void()> stow_cb_;
};

}  // namespace petit
