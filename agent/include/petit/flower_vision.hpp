#pragma once

#include <array>
#include <cstdint>
#include <filesystem>
#include <map>
#include <optional>
#include <string>
#include <string_view>
#include <utility>
#include <vector>

#include "petit/image.hpp"
#include "petit/perception/onnx/backpack_item_recognizer.hpp"
#include "petit/resource_resolver.hpp"
#include "petit/types.hpp"

namespace petit {

inline constexpr int kFlowerHeaderBottom = 70;
inline constexpr int kFlowerBottomShadeY = 600;
inline constexpr int kFlowerMinGridJunctions = 9;

inline bool flower_over_load_meter(Point pt) {
    return pt.x >= 900 && pt.x <= 1025 && pt.y < kFlowerHeaderBottom;
}

struct FlowerGrid {
    Point center{};
    std::pair<double, double> right{0.0, 0.0};
    std::pair<double, double> down{0.0, 0.0};
    double perspective = 0.0;

    Point point(int col, int row) const;
    double pitch() const;
};

struct FlowerStack {
    std::string name;
    bool bud = false;
    std::optional<int> count;
    Point center{};
    std::pair<int, int> card_size{80, 80};
};

// 检测局部俯视粗网格（拒绝非俯视视角与非网格界面）。输入帧为归一化 1280x720 BGR24/BGRA32。
std::optional<FlowerGrid> flower_grid_near(const ImageView& frame,
                                           Point cursor,
                                           double vertical_scale = 1.0,
                                           double horizontal_scale = 1.0);

// 检测镜头是否相对参考帧发生位移（避开工具栏与底栏）。
bool flower_camera_moved(const ImageView& before, const ImageView& current);

// 识别绿色可放框（blocked=false）或红色障碍框（blocked=true）的中心点。
std::optional<Point> flower_preview_center(const ImageView& frame,
                                           Point expected,
                                           const FlowerGrid& grid,
                                           bool blocked = false);

// 对比落位前后同一格中心 32x32 区域是否出现新增花株/花苞变化。
bool flower_drop_visible(const ImageView& before, const ImageView& after, Point center);

class FlowerVision {
public:
    // 与 flower_dock_bank.bin（7-view 原型）严格对齐的 80x80 花卡中心正方形裁剪框。
    static constexpr Rect kFlowerTileIconCrop{5, 5, 69, 69};
    // 经 930 压力卡实测标定的两档开放集门限：NCNN/FP32 达 96.02% 召回 @ 100% 精度；
    // 非 NCNN（ORT INT8）量化噪声略高，收紧至 0.88/0.030（99.85% 精度），不确定项无感回退 1656-D。
    static constexpr float kFlowerBankMinCosNcnn = 0.85f;
    static constexpr float kFlowerBankMinMarginNcnn = 0.025f;
    static constexpr float kFlowerBankMinCosOrt = 0.88f;
    static constexpr float kFlowerBankMinMarginOrt = 0.030f;

    static constexpr std::string_view kFlowerDockBankRelPath = "mobile_exp/flower_dock_bank.bin";
    static constexpr std::string_view kFlowerDockCatalogRelPath = "mobile_exp/flower_dock_catalog.json";

    FlowerVision(double vertical_scale = 1.0, double horizontal_scale = 1.0);

    bool load_from_resolver(const ResourceResolver& resolver);
    bool load_from_dirs(const std::filesystem::path& inventory_dir,
                        const std::filesystem::path& ui_dir);

    // 借用共享 BackpackItemRecognizer 主干（非拥有指针，遵循 set_reticle_classifier 约定）。
    void set_item_recognizer(const BackpackItemRecognizer* rec) noexcept;
    [[nodiscard]] const BackpackItemRecognizer* item_recognizer() const noexcept { return item_recognizer_; }

    // 加载 186 类花朵建筑栏原型库（mobile_exp/flower_dock_bank.bin + 可选 catalog）；
    // 缺失、损坏或类别/花名对齐校验未通过时自动清空并回退 icons.npy 1656-D 匹配。
    [[nodiscard]] bool load_flower_bank(const ResourceResolver& resolver);
    [[nodiscard]] bool load_flower_bank_files(const std::filesystem::path& bank_path,
                                              const std::filesystem::path& catalog_path = {});
    [[nodiscard]] bool set_flower_bank(BackpackPrototypeBank bank);
    void clear_flower_bank() noexcept { flower_bank_.reset(); }
    [[nodiscard]] bool flower_bank_loaded() const noexcept { return flower_bank_.loaded(); }
    [[nodiscard]] const BackpackPrototypeBank& flower_bank() const noexcept { return flower_bank_; }

    [[nodiscard]] static BackpackScanOptions make_flower_bank_match_options(
        ActiveExecutionProvider active_ep) noexcept;

    bool loaded() const { return loaded_; }
    double sy() const { return sy_; }
    double sx() const { return sx_; }
    const std::vector<std::string>& names() const { return names_; }
    int unidentified_cards() const { return unidentified_cards_; }

    std::optional<Point> button(const ImageView& frame, std::string_view name) const;
    std::optional<Point> collapse_button(const ImageView& frame) const;
    static Image make_collapse_glyph();
    bool flowers_open(const ImageView& frame) const;
    // 返回 "raised" / "items" / "plants" / "flowers" 或 nullopt
    std::optional<std::string> menu_stage(const ImageView& frame) const;
    bool selector_open(const ImageView& frame, Point pt) const;
    [[nodiscard]] const std::map<std::string, double>& last_ten_scores() const noexcept {
        return last_ten_scores_;
    }

    // 底部只读翻页进度条左右边界 (left, right)
    std::optional<std::pair<int, int>> page_progress(const ImageView& frame) const;

    // 翻页前后通过共享花卡计算实际位移像素
    std::optional<int> card_shift(const ImageView& before,
                                  const ImageView& after,
                                  int direction,
                                  int advance,
                                  int thumb_width) const;

    // 识别底栏完整花卡框（highlighted=true 仅识别高亮悬浮卡）
    std::vector<Rect> card_boxes(const ImageView& frame, bool highlighted = false) const;

    // 识别单张 80x80 花卡对应的索引（2*i=花苞, 2*i+1=花株）：优先神经网络原型快路径，不确定时回退 1656-D。
    [[nodiscard]] std::optional<int> identify_tile(const Image& tile) const;

    // 识别当前页所有可辨识花卡（名称、花苞/花株、数量、位置）
    std::vector<FlowerStack> stacks(const ImageView& frame);

private:
    struct UiTemplates {
        Image plant;     // Gray8
        Image flower;    // Gray8
        Image ten;       // Gray8
        Image selector;  // Gray8
        Image collapse;  // Gray8
        Image brush;     // BGR24
        Image moon;      // BGR24
        Image items;     // BGR24
        // 234 x (12*8) uint8 digits + 234 int32 labels
        std::vector<std::uint8_t> digits;
        int digit_count = 0;
        std::vector<std::int32_t> labels;
    };

    std::optional<Point> match_ui(const ImageView& image, std::string_view name) const;
    std::optional<Point> match_in_quiet(const ImageView& frame,
                                        std::string_view name,
                                        const Rect& roi) const;
    static std::optional<std::pair<double, Point>> match_template_scored(const ImageView& image,
                                                                         const ImageView& target);
    static Image strip_bright_background(const ImageView& mask, const ImageView& target);
    static bool ten_digits_present(const ImageView& patch, const ImageView& target);
    std::optional<Point> match_ten(const ImageView& frame,
                                   const ImageView& roi,
                                   Point offset,
                                   const Image& mask) const;
    std::vector<Rect> split_card_blob(const Image& mask, int x, int y, int w, int h) const;
    static Image card_tile(const ImageView& frame, const Rect& box);
    std::optional<int> read_count(const Image& tile) const;

    double sy_ = 1.0;
    double sx_ = 1.0;
    bool loaded_ = false;
    int unidentified_cards_ = 0;

    UiTemplates ui_{};
    std::vector<std::string> names_;
    // icons_: num_icons * kFeatureDim (23*24*3 = 1656)
    static constexpr int kFeatureDim = 23 * 24 * 3;
    std::vector<float> icon_features_;
    std::vector<float> icon_energy_;
    int icon_count_ = 0;

    const BackpackItemRecognizer* item_recognizer_ = nullptr;
    BackpackPrototypeBank flower_bank_{};
    mutable std::map<std::string, double> last_ten_scores_;
};

} // namespace petit
