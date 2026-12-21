#pragma once

#include <optional>
#include <string>
#include <vector>

#include "petit/image.hpp"
#include "petit/resource_resolver.hpp"

namespace petit {

// 节奏挑战报名展牌单步移动指令（对标上游 PR #992 SignMove）。
struct SignMove {
    std::string reason;
    int dx = 0;            // 水平视角转向（正向右，负向左，范围 [-300, 300] 或扫描 360）
    double forward = 0.0;  // 向前推进时长（秒），>0 时执行前进而非转向
};

// 视觉搜索与短时跟踪节奏挑战报名展牌（对标上游 PR #992 SignSearch）。
// 仅静态多尺度模板匹配可播下新的跟踪 patch，跟踪失锁时支持背景位移确认与回扫恢复。
class RhythmSignSearch {
public:
    static constexpr int kSearchWidth = 640;
    static constexpr int kSearchHeight = 360;
    static constexpr double kMatchThreshold = 0.77;

    RhythmSignSearch() = default;

    // 从资源解析器加载 7 张 signup_sign*.png 并构建多尺度模板金字塔。
    bool load_from_resolver(const ResourceResolver& resolver);

    // 单元测试注入自定义模板（已缩放至 640x360 搜索空间）。
    void add_template(Image templ);
    void clear_templates();
    std::size_t template_count() const noexcept { return templates_.size(); }

    void reset();

    // 根据当前帧输出下一步转向或前进一步动作。
    SignMove next_move(const ImageView& frame);

private:
    struct SignMatch {
        int x = 0;
        int y = 0;
        int width = 0;
        int height = 0;
        double score = 0.0;
        double center() const noexcept { return static_cast<double>(x) + static_cast<double>(width) * 0.5; }
    };

    static std::optional<SignMatch> match_best(const ImageView& scene, const std::vector<Image>& templates);
    static Image extract_background(const ImageView& scene);
    static bool confirm_turn_shift(const ImageView& prev_bg, const ImageView& curr_bg, double expected_shift_x);

    std::optional<double> track(const ImageView& scene);
    void remember(const ImageView& scene, const SignMatch& hit);
    SignMove recover_or_scan(const ImageView& scene);

    std::vector<Image> templates_;
    std::vector<Image> patches_;
    double expected_x_ = 320.0;
    int last_turn_ = 0;
    std::optional<Image> before_turn_;
    std::vector<int> recovery_;
};

} // namespace petit
