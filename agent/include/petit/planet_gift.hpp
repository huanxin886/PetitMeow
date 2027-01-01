#pragma once

#include <array>
#include <functional>
#include <string>
#include <vector>

#include "petit/coord_mapper.hpp"
#include "petit/image.hpp"
#include "petit/resource_resolver.hpp"

namespace petit {

// PR #1871：常驻探索辅助「自动赠礼（友情惊喜礼盒）」720p 状态机。
// 靠近赠礼台或打开礼物面板后，校验「友情惊喜礼盒」与「赠送」同时出现且相对位置合法才点击赠送，点击后进入 5s 冷却。
class PlanetGiftHelper {
public:
    enum class Stage {
        Ready,
        Opening,
        Selected,
    };

    enum class StepOutcome {
        None,
        OpenedStand,
        SelectedBox,
        SentGift,
        InputFailed,
    };

    static constexpr double kSendCooldownS = 5.0;
    static constexpr double kPanelDelayS = 0.55;
    static constexpr double kPanelTimeoutS = 8.0;
    static constexpr double kCheckIntervalS = 0.25;

    static constexpr double kPromptThreshold = 0.77;
    static constexpr double kPromptEarlyExitThreshold = 0.30;
    static constexpr double kPanelThreshold = 0.77;
    static constexpr double kBoxThreshold = 0.81;
    static constexpr double kNameThreshold = 0.69;
    static constexpr double kSendThreshold = 0.72;
    static constexpr double kHighConfidenceBreak = 0.90;

    static constexpr double kRelDxMin720 = -4.0;
    static constexpr double kRelDxMax720 = 75.0;
    static constexpr double kRelDyMin720 = 160.0;
    static constexpr double kRelDyMax720 = 360.0;

    bool init_from_resolver(const ResourceResolver& resolver);
    [[nodiscard]] bool ready() const noexcept { return ready_; }
    [[nodiscard]] Stage stage() const noexcept { return stage_; }
    [[nodiscard]] double cooldown_until() const noexcept { return until_s_; }

    // 返回值指示本帧是否触发了赠礼交互；调用方应在 acted != None 时跳过本帧后续拾取/跳跃以避免误触。
    StepOutcome step(const ImageView& frame_bgr,
                     const CoordMapper& mapper,
                     double now_s,
                     const std::function<double()>& clock_now_s,
                     const std::function<bool(Point)>& tap_fn,
                     const std::function<void(const std::string&)>& log_fn);

    static bool is_valid_send_relative_offset(double dx_720, double dy_720) noexcept;

private:
    enum Key : std::size_t {
        kPrompt = 0,
        kPanel = 1,
        kBox = 2,
        kName = 3,
        kSend = 4,
        kKeyCount = 5,
    };

    struct TemplateVariant {
        Image gray;
        Image inverted_gray; // 仅 send 使用，支持聚焦反色按钮的 |TM_CCOEFF_NORMED|
    };

    struct LocateHit {
        double score = -1.0;
        Point center{};
    };

    bool rebuild_scaled_bank(double scale);
    LocateHit locate(const ImageView& gray, Key key, const CoordMapper& mapper) const;

    std::array<Image, kKeyCount> base_gray_{};
    std::array<std::vector<TemplateVariant>, kKeyCount> scaled_bank_{};
    double cached_scale_ = -1.0;
    bool ready_ = false;
    Stage stage_ = Stage::Ready;
    int panel_misses_ = 0;
    double until_s_ = -1e9;
    double deadline_s_ = 0.0;
    std::string details_;
};

} // namespace petit
