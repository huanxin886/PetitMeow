#include <algorithm>
#include <array>
#include <cmath>
#include <cstdint>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <filesystem>
#include <fstream>
#include <iostream>
#include <limits>
#include <map>
#include <random>
#include <string>
#include <system_error>
#include <vector>

#include "petit/coastal_ai.hpp"
#include "petit/coord_mapper.hpp"
#include "petit/flower_placement.hpp"
#include "petit/flower_vision.hpp"
#include "petit/image.hpp"
#include "petit/json_lite.hpp"
#include "petit/ort_session.hpp"
#include "petit/perception/onnx/backpack_item_recognizer.hpp"
#include "petit/perception/onnx/vision_telemetry_observer.hpp"
#include "petit/resource_resolver.hpp"
#include "petit/tasks.hpp"
#include "petit/touch_guard.hpp"
#include "perception/flower/flower_internal.hpp"
#include "tasks/flower/flower_placement_internal.hpp"

namespace {

int g_failed = 0;

#define CHECK(cond)                                                                      \
    do {                                                                                 \
        if (!(cond)) {                                                                   \
            std::cerr << "[FAIL] " << __FILE__ << ":" << __LINE__ << ": " #cond << "\n"; \
            ++g_failed;                                                                  \
        }                                                                                \
    } while (0)

std::filesystem::path find_repo_resource_root() {
    if (const char* env_dir = std::getenv("PETIT_REPO_RESOURCE_DIR"); env_dir != nullptr && *env_dir != '\0') {
        std::filesystem::path env_path(env_dir);
        if (std::filesystem::exists(env_path / "data" / "flower_inventory" / "names.json")) {
            return env_path;
        }
    }
    std::filesystem::path p = std::filesystem::current_path();
    for (int i = 0; i < 6; ++i) {
        auto cand = p / "resource" / "resource";
        if (std::filesystem::exists(cand / "data" / "flower_inventory" / "names.json")) {
            return cand;
        }
        if (!p.has_parent_path()) break;
        p = p.parent_path();
    }
    return {};
}

// 绘制合成俯视粗网格（含填充菱形交点），用于测试 flower_grid_near。
petit::Image make_synthetic_grid_frame(int pitch = 56, int origin_x = 460, int origin_y = 180) {
    petit::Image img(1280, 720, petit::PixelFormat::BGR24);
    img.fill_bgr(45, 95, 55); // 草地底色
    // 绘制 7x7 粗网格线与菱形交点
    for (int r = 0; r < 7; ++r) {
        const int y = origin_y + r * pitch;
        for (int x = origin_x - 20; x <= origin_x + 6 * pitch + 20; ++x) {
            if (x >= 0 && x < 1280) {
                for (int dy = -1; dy <= 1; ++dy) {
                    if (y + dy >= 0 && y + dy < 720) {
                        img.set_bgr(x, y + dy, 225, 225, 225);
                    }
                }
            }
        }
    }
    for (int c = 0; c < 7; ++c) {
        const int x = origin_x + c * pitch;
        for (int y = origin_y - 20; y <= origin_y + 6 * pitch + 20; ++y) {
            if (y >= 0 && y < 720) {
                for (int dx = -1; dx <= 1; ++dx) {
                    if (x + dx >= 0 && x + dx < 1280) {
                        img.set_bgr(x + dx, y, 225, 225, 225);
                    }
                }
            }
        }
    }
    for (int r = 0; r < 7; ++r) {
        for (int c = 0; c < 7; ++c) {
            const int cx = origin_x + c * pitch;
            const int cy = origin_y + r * pitch;
            for (int dy = -5; dy <= 5; ++dy) {
                for (int dx = -5; dx <= 5; ++dx) {
                    if (std::abs(dx) + std::abs(dy) <= 5) {
                        const int px = cx + dx;
                        const int py = cy + dy;
                        if (px >= 0 && px < 1280 && py >= 0 && py < 720) {
                            img.set_bgr(px, py, 240, 240, 240);
                        }
                    }
                }
            }
        }
    }
    return img;
}

void test_load_real_flower_resources() {
    const auto res_root = find_repo_resource_root();
    CHECK(!res_root.empty());
    if (res_root.empty()) return;

    petit::ResourceResolver resolver(res_root, res_root.parent_path());
    petit::FlowerVision vision(1.0, 1.0);
    CHECK(vision.load_from_resolver(resolver));
    CHECK(vision.loaded());
    CHECK(vision.names().size() == 93);
}

void test_grid_near_and_camera_moved() {
    const petit::Image grid_frame = make_synthetic_grid_frame(56, 460, 180);
    const auto g = petit::flower_grid_near(grid_frame.view(), petit::Point{640, 360});
    CHECK(g.has_value());
    if (g) {
        CHECK(std::abs(g->pitch() - 56.0) < 1.5);
        CHECK(std::abs(g->right.first - 56.0) < 1.5);
        CHECK(std::abs(g->down.second - 56.0) < 1.5);
    }

    // 空白帧必须被拒绝
    petit::Image blank(1280, 720, petit::PixelFormat::BGR24);
    blank.fill_bgr(45, 95, 55);
    CHECK(!petit::flower_grid_near(blank.view(), petit::Point{640, 360}).has_value());

    // 构造带非周期哈希纹理的地面帧验证 camera_moved
    petit::Image tex_a(1280, 720, petit::PixelFormat::BGR24);
    petit::Image tex_b(1280, 720, petit::PixelFormat::BGR24);
    for (int y = 0; y < 720; ++y) {
        for (int x = 0; x < 1280; ++x) {
            std::uint32_t h = (static_cast<std::uint32_t>(x) * 2654435761u) ^
                              (static_cast<std::uint32_t>(y) * 2246822519u);
            h ^= (h >> 16);
            h *= 2246822519u;
            const auto v = static_cast<std::uint8_t>(40 + (h % 160));
            tex_a.set_bgr(x, y, v, v, v);
        }
    }
    // 平移 (12, 0)
    for (int y = 0; y < 720; ++y) {
        for (int x = 0; x < 1280; ++x) {
            const int sx = std::max(0, std::min(1279, x - 12));
            const auto* p = tex_a.ptr(sx, y);
            tex_b.set_bgr(x, y, p[0], p[1], p[2]);
        }
    }
    CHECK(!petit::flower_camera_moved(tex_a.view(), tex_a.view()));
    CHECK(petit::flower_camera_moved(tex_a.view(), tex_b.view()));
}

void test_preview_center_and_drop_visible() {
    petit::FlowerGrid g{};
    g.center = petit::Point{640, 360};
    g.right = {56.0, 0.0};
    g.down = {0.0, 56.0};

    // 1. 绿色可放框（中空轮廓）
    petit::Image green_frame(1280, 720, petit::PixelFormat::BGR24);
    green_frame.fill_bgr(50, 70, 60);
    for (int y = 360 - 28; y <= 360 + 28; ++y) {
        for (int x = 640 - 28; x <= 640 + 28; ++x) {
            const bool border = (std::abs(x - 640) >= 24 || std::abs(y - 360) >= 24);
            if (border) {
                green_frame.set_bgr(x, y, 20, 210, 120); // 10*b<=3*g, r<=g, 5*r>=2*g, g>=128
            }
        }
    }
    const auto g_center = petit::flower_preview_center(green_frame.view(), petit::Point{640, 360}, g, false);
    CHECK(g_center.has_value());
    if (g_center) {
        CHECK(std::abs(g_center->x - 640) <= 2);
        CHECK(std::abs(g_center->y - 360) <= 2);
    }
    CHECK(!petit::flower_preview_center(green_frame.view(), petit::Point{640, 360}, g, true).has_value());

    // 2. 红色阻塞框（实心填充）
    petit::Image red_frame(1280, 720, petit::PixelFormat::BGR24);
    red_frame.fill_bgr(50, 70, 60);
    red_frame.fill_rect_bgr(petit::Rect{640 - 28, 360 - 28, 57, 57}, 40, 50, 200);
    const auto r_center = petit::flower_preview_center(red_frame.view(), petit::Point{640, 360}, g, true);
    CHECK(r_center.has_value());
    if (r_center) {
        CHECK(std::abs(r_center->x - 640) <= 2);
        CHECK(std::abs(r_center->y - 360) <= 2);
    }

    // 3. 蓝地砖中空绿框
    petit::Image blue_frame(1280, 720, petit::PixelFormat::BGR24);
    blue_frame.fill_bgr(130, 140, 120); // blue ground: b>=48, 5*b>=2*g
    for (int y = 360 - 28; y <= 360 + 28; ++y) {
        for (int x = 640 - 28; x <= 640 + 28; ++x) {
            const bool border = (std::abs(x - 640) >= 24 || std::abs(y - 360) >= 24);
            if (border) {
                blue_frame.set_bgr(x, y, 120, 210, 150); // 10*b<=7*g, 5*r>=2*g, g>=185, g-b>=55, g-r>=35
            }
        }
    }
    const auto b_center = petit::flower_preview_center(blue_frame.view(), petit::Point{640, 360}, g, false);
    CHECK(b_center.has_value());

    // 4. flower_drop_visible
    petit::Image before(1280, 720, petit::PixelFormat::BGR24);
    before.fill_bgr(50, 90, 60);
    petit::Image after = before.clone();
    CHECK(!petit::flower_drop_visible(before.view(), after.view(), petit::Point{640, 360}));
    // 单像素细线不应误判
    for (int x = 630; x <= 650; ++x) after.set_bgr(x, 360, 240, 240, 240);
    CHECK(!petit::flower_drop_visible(before.view(), after.view(), petit::Point{640, 360}));
    // 实心花苞/花株变化应检出
    after.fill_rect_bgr(petit::Rect{632, 352, 16, 16}, 40, 60, 230);
    CHECK(petit::flower_drop_visible(before.view(), after.view(), petit::Point{640, 360}));
}

void test_card_boxes_and_progress_bar() {
    petit::FlowerVision vision(1.0, 1.0);
    petit::Image frame(1280, 720, petit::PixelFormat::BGR24);
    frame.fill_bgr(40, 60, 50);
    // 模拟两张正常花卡（暖灰褐 BGR=(75, 84, 92), R-G=8>=3, G-B=9>=3, 80x80）
    frame.fill_rect_bgr(petit::Rect{120, 604, 80, 80}, 75, 84, 92);
    frame.fill_rect_bgr(petit::Rect{220, 604, 80, 80}, 75, 84, 92);
    // 模拟一张高亮花卡（BGR=(95, 106, 115)）
    frame.fill_rect_bgr(petit::Rect{320, 604, 80, 80}, 95, 106, 115);
    // 模拟底部只读进度条（y=700..708, x=100..400, BGR=(122, 135, 140)）
    frame.fill_rect_bgr(petit::Rect{100, 700, 300, 8}, 122, 135, 140);

    const auto normal = vision.card_boxes(frame.view(), false);
    CHECK(normal.size() == 2);
    const auto hi = vision.card_boxes(frame.view(), true);
    CHECK(hi.size() == 1);
    const auto prog = vision.page_progress(frame.view());
    CHECK(prog.has_value());
    if (prog) {
        CHECK(prog->first == 100);
        CHECK(prog->second == 400);
    }
}

void test_inventory_counts_and_targets() {
    std::vector<petit::FlowerStack> stacks = {
        {"红玫瑰", true, 3, {100, 640}, {80, 80}},
        {"红玫瑰", false, 5, {200, 640}, {80, 80}},
        {"红玫瑰", true, 3, {100, 640}, {80, 80}}, // 翻页重复一致
        {"白百合", false, 2, {300, 640}, {80, 80}},
    };
    std::map<std::string, int> req = {{"红玫瑰", 8}, {"白百合", 2}};
    const auto ok = petit::flower_inventory_counts(stacks, &req);
    CHECK(ok.ok());
    if (ok.ok()) {
        CHECK(ok.value.at("红玫瑰") == 8);
        CHECK(ok.value.at("白百合") == 2);
    }

    // 缺货报错
    std::map<std::string, int> short_req = {{"红玫瑰", 9}};
    const auto short_res = petit::flower_inventory_counts(stacks, &short_req);
    CHECK(!short_res.ok());
    CHECK(short_res.error.find("缺 1 株") != std::string::npos);

    // 两次读数不一致报错
    auto bad_stacks = stacks;
    bad_stacks.push_back({"红玫瑰", true, 4, {100, 640}, {80, 80}});
    const auto dup_res = petit::flower_inventory_counts(bad_stacks, &req);
    CHECK(!dup_res.ok());
    CHECK(dup_res.error.find("两次库存读数不一致") != std::string::npos);

    // parse_flower_targets
    const auto parsed = petit::parse_json(
        R"({"rows":2,"cols":2,"cells":["红玫瑰",null,"白百合","红玫瑰"],"obstacles":[false,false,true,false]})");
    CHECK(parsed.ok());
    const std::vector<std::string> names = {"红玫瑰", "白百合"};
    const auto targets = petit::parse_flower_targets(parsed.value, names);
    CHECK(targets.ok());
    if (targets.ok()) {
        CHECK(targets.value.size() == 2);
        CHECK(targets.value[0].row == 0 && targets.value[0].col == 0);
        CHECK(targets.value[1].row == 1 && targets.value[1].col == 1);
    }

    // 未知花名拒绝
    const auto bad_name = petit::parse_json(R"({"rows":1,"cols":1,"cells":["未知花"]})");
    CHECK(!petit::parse_flower_targets(bad_name.value, names).ok());
}

void test_geometry_and_layout() {
    CHECK(petit::flower_drag_margin(1080) == 67);
    CHECK(petit::flower_pickup_side_margin(1920) == 67);
    CHECK(petit::flower_drag_top_limit(1080, true) == 70);

    // 负载条避让
    const auto dp = petit::flower_drag_point(petit::Point{950, 60});
    CHECK(!petit::flower_over_load_meter(dp));

    petit::FlowerGrid g{};
    g.center = petit::Point{640, 360};
    g.right = {52.0, 0.0};
    g.down = {0.0, 52.0};
    const auto pts = petit::flower_layout_points(g, 3, 3, 50, 670);
    CHECK(pts.size() == 9);

    const auto corners = petit::flower_corner_indices(3, 3);
    CHECK(corners.size() == 4);
    CHECK(corners[0] == 0 && corners[1] == 2 && corners[2] == 8 && corners[3] == 6);

    const auto single_row = petit::flower_corner_indices(1, 3);
    CHECK(single_row.size() == 2);

    std::map<int, petit::Point> measured;
    measured[0] = petit::Point{pts[0].x + 4, pts[0].y + 2};
    measured[8] = petit::Point{pts[8].x + 4, pts[8].y + 2};
    measured[2] = petit::Point{pts[2].x + 4, pts[2].y + 2};
    measured[6] = petit::Point{pts[6].x + 4, pts[6].y + 2};
    const auto aligned = petit::flower_align_to_corners(pts, 3, 3, measured);
    CHECK(aligned.size() == 9);
    CHECK(aligned[4].x == pts[4].x + 4 && aligned[4].y == pts[4].y + 2);
}

void test_checkpoint_resume_and_guardrails() {
    const auto tmp_dir = std::filesystem::temp_directory_path() / "petit_test_flower_ckpt";
    std::error_code ec;
    std::filesystem::remove_all(tmp_dir, ec);
    const auto ckpt = tmp_dir / "flower_progress.json";

    const auto params_restart = petit::parse_json(
        R"({"rows":2,"cols":2,"cells":["红玫瑰","白百合",null,"红玫瑰"],"obstacles":[false,false,false,false],"track":true,"restart":true})");
    const std::vector<std::string> names = {"红玫瑰", "白百合"};
    const auto targets = petit::parse_flower_targets(params_restart.value, names);
    CHECK(targets.ok());

    std::vector<int> confirmed;
    const auto r1 = petit::flower_prepare_resume_checkpoint(ckpt, params_restart.value, targets.value, confirmed);
    CHECK(r1.ok());
    CHECK(r1.value.size() == 3);
    CHECK(std::filesystem::exists(ckpt));

    // 写入 1 株已确认，测试 resume
    {
        auto doc = petit::parse_json(
            R"({"layout":{"rows":2,"cols":2,"cells":["红玫瑰","白百合",null,"红玫瑰"],"obstacles":[false,false,false,false]},"confirmed":[0],"pending":null})");
        std::ofstream ofs(ckpt, std::ios::binary | std::ios::trunc);
        ofs << doc.value.dump();
    }
    const auto params_resume = petit::parse_json(
        R"({"rows":2,"cols":2,"cells":["红玫瑰","白百合",null,"红玫瑰"],"obstacles":[false,false,false,false],"track":true,"resume":true})");
    const auto r2 = petit::flower_prepare_resume_checkpoint(ckpt, params_resume.value, targets.value, confirmed);
    CHECK(r2.ok());
    CHECK(confirmed.size() == 1 && confirmed[0] == 0);
    CHECK(r2.value.size() == 2);

    // 存在 pending 时拒绝恢复
    {
        auto doc = petit::parse_json(
            R"({"layout":{"rows":2,"cols":2,"cells":["红玫瑰","白百合",null,"红玫瑰"],"obstacles":[false,false,false,false]},"confirmed":[0],"pending":1})");
        std::ofstream ofs(ckpt, std::ios::binary | std::ios::trunc);
        ofs << doc.value.dump();
    }
    const auto r3 = petit::flower_prepare_resume_checkpoint(ckpt, params_resume.value, targets.value, confirmed);
    CHECK(!r3.ok());
    CHECK(r3.error.find("落位结果未知") != std::string::npos);

    // 超出 15x15 护栏拦截
    petit::TaskContext ctx{};
    const auto over = petit::run_flower_placement(ctx, R"({"mode":"place","rows":16,"cols":4})");
    CHECK(!over.ok);
    CHECK(over.message.find("最多支持 15×15") != std::string::npos);

    // 无效 JSON 护栏
    const auto bad_json = petit::run_flower_placement(ctx, "{invalid");
    CHECK(!bad_json.ok);

    // UI 选项 FlowerPlacement_PlanJson 契约：空 plan_json 友好提示、非法 plan_json 拒绝、嵌套 15x15 拦截
    const auto empty_plan = petit::run_flower_placement(ctx, R"({"mode":"place","plan_json":""})");
    CHECK(!empty_plan.ok);
    CHECK(empty_plan.message.find("FlowerPlacement_PlanJson") != std::string::npos);

    const auto bad_plan = petit::run_flower_placement(ctx, R"({"mode":"place","plan_json":"{broken"})");
    CHECK(!bad_plan.ok);
    CHECK(bad_plan.message.find("plan_json") != std::string::npos);
    CHECK(bad_plan.message.find("cells") != std::string::npos);

    const auto nested_over = petit::run_flower_placement(
        ctx, R"({"mode":"place","plan_json":"{\"rows\":16,\"cols\":4,\"cells\":[]}"})");
    CHECK(!nested_over.ok);
    CHECK(nested_over.message.find("最多支持 15×15") != std::string::npos);

    std::filesystem::remove_all(tmp_dir, ec);
}

void draw_filled_ellipse_bgr(petit::Image& img,
                             petit::Point center,
                             int rx,
                             int ry,
                             std::uint8_t b,
                             std::uint8_t g,
                             std::uint8_t r) {
    if (rx <= 0 || ry <= 0) return;
    const double inv_rx2 = 1.0 / static_cast<double>(rx * rx);
    const double inv_ry2 = 1.0 / static_cast<double>(ry * ry);
    for (int dy = -ry; dy <= ry; ++dy) {
        const int py = center.y + dy;
        if (py < 0 || py >= img.height()) continue;
        for (int dx = -rx; dx <= rx; ++dx) {
            const int px = center.x + dx;
            if (px < 0 || px >= img.width()) continue;
            if (static_cast<double>(dx * dx) * inv_rx2 + static_cast<double>(dy * dy) * inv_ry2 <= 1.0) {
                img.set_bgr(px, py, b, g, r);
            }
        }
    }
}

void draw_ui_glyph(petit::Image& frame,
                   const petit::Image& tpl_gray,
                   petit::Point center,
                   std::array<std::uint8_t, 3> ink,
                   std::optional<std::array<std::uint8_t, 3>> bg = std::nullopt) {
    const int w = tpl_gray.width();
    const int h = tpl_gray.height();
    const int x0 = center.x - w / 2;
    const int y0 = center.y - h / 2;
    for (int y = 0; y < h; ++y) {
        const int py = y0 + y;
        if (py < 0 || py >= frame.height()) continue;
        const std::uint8_t* trow = tpl_gray.row(y);
        for (int x = 0; x < w; ++x) {
            const int px = x0 + x;
            if (px < 0 || px >= frame.width()) continue;
            if (bg.has_value()) {
                frame.set_bgr(px, py, (*bg)[0], (*bg)[1], (*bg)[2]);
            }
            if (trow[x] > 127u) {
                frame.set_bgr(px, py, ink[0], ink[1], ink[2]);
            }
        }
    }
}

petit::Image scale_brightness_bgr(const petit::Image& src, double alpha, double beta) {
    petit::Image out(src.width(), src.height(), petit::PixelFormat::BGR24);
    for (int y = 0; y < src.height(); ++y) {
        const std::uint8_t* sr = src.row(y);
        std::uint8_t* dr = out.row(y);
        for (int x = 0; x < src.width() * 3; ++x) {
            const int v = static_cast<int>(std::lround(static_cast<double>(sr[x]) * alpha + beta));
            dr[x] = static_cast<std::uint8_t>(std::clamp(v, 0, 255));
        }
    }
    return out;
}

void test_snow_menu_contrast_and_yellow_dark_flower_pr1508() {
    const auto res_root = find_repo_resource_root();
    CHECK(!res_root.empty());
    if (res_root.empty()) return;

    const auto ui_dir = res_root / "data" / "flower_ui";
    const auto tpl_plant = petit::flower_detail::load_npy_gray8(ui_dir / "plant.npy");
    const auto tpl_flower = petit::flower_detail::load_npy_gray8(ui_dir / "flower.npy");
    const auto tpl_ten = petit::flower_detail::load_npy_gray8(ui_dir / "ten.npy");
    const auto tpl_selector = petit::flower_detail::load_npy_gray8(ui_dir / "selector.npy");
    CHECK(tpl_plant.has_value() && tpl_flower.has_value() && tpl_ten.has_value() && tpl_selector.has_value());
    if (!tpl_plant || !tpl_flower || !tpl_ten || !tpl_selector) return;

    petit::ResourceResolver resolver(res_root, res_root.parent_path());
    petit::FlowerVision vision(1.0, 1.0);
    CHECK(vision.load_from_resolver(resolver));

    // 原生 1280x720 雪地背景：雪地本身与文字都会通过原有白字阈值。
    petit::Image frame(1280, 720, petit::PixelFormat::BGR24);
    frame.fill_bgr(202, 218, 223);
    const petit::Point plant{797, 720 - 203};
    const petit::Point flower{265, 720 - 142};
    const petit::Point ten{1280 - 110, 131};
    const petit::Point selector{1280 - 50, 131};
    const std::array<std::uint8_t, 3> white_ink{217, 250, 255};
    const std::array<std::uint8_t, 3> dark_ink{50, 71, 90};

    draw_ui_glyph(frame, *tpl_selector, selector, white_ink, std::array<std::uint8_t, 3>{63, 69, 71});
    CHECK(!vision.menu_stage(frame.view()).has_value());
    CHECK(!vision.button(frame.view(), "flower").has_value());
    CHECK(!vision.button(frame.view(), "ten").has_value());

    draw_ui_glyph(frame, *tpl_plant, plant, white_ink);
    draw_ui_glyph(frame, *tpl_ten, ten, white_ink);
    const auto p_plant = vision.button(frame.view(), "plant");
    const auto p_ten = vision.button(frame.view(), "ten");
    CHECK(p_plant.has_value() && std::abs(p_plant->x - plant.x) <= 1 && std::abs(p_plant->y - plant.y) <= 1);
    CHECK(p_ten.has_value() && std::abs(p_ten->x - ten.x) <= 1 && std::abs(p_ten->y - ten.y) <= 1);
    CHECK(vision.menu_stage(frame.view()) == std::optional<std::string>("items"));

    // 植物下划线亮黄 + 左侧其他子分类黄色选中圆盘，但尚未画出花卉按钮 -> 仍不可误判。
    frame.fill_rect_bgr(petit::Rect{plant.x - 18, plant.y + 15, 36, 6}, 95, 231, 255);
    draw_filled_ellipse_bgr(frame, petit::Point{63, flower.y}, 24, 24, 95, 231, 255);
    draw_filled_ellipse_bgr(frame, petit::Point{63, flower.y}, 9, 9, 50, 71, 90);
    CHECK(!vision.menu_stage(frame.view()).has_value());

    // 画出白色未选中花卉图标 -> 识别为 plants（含淡白雾化画面）。
    draw_ui_glyph(frame, *tpl_flower, flower, white_ink);
    const auto p_flower = vision.button(frame.view(), "flower");
    CHECK(p_flower.has_value() && std::abs(p_flower->x - flower.x) <= 1 && std::abs(p_flower->y - flower.y) <= 1);
    CHECK(vision.menu_stage(frame.view()) == std::optional<std::string>("plants"));
    CHECK(vision.menu_stage(scale_brightness_bgr(frame, 0.65, 90.0).view()) == std::optional<std::string>("plants"));

    // 暖色地面落在白花背后：不得误判为花卉栏已选中。
    draw_filled_ellipse_bgr(frame, flower, 24, 24, 110, 180, 190);
    draw_ui_glyph(frame, *tpl_flower, flower, white_ink);
    CHECK(vision.button(frame.view(), "flower").has_value());
    CHECK(!vision.flowers_open(frame.view()));
    CHECK(vision.menu_stage(frame.view()) == std::optional<std::string>("plants"));

    // 真正选中花卉栏：黄底圆盘 + 深色花形。
    draw_filled_ellipse_bgr(frame, flower, 24, 24, 95, 231, 255);
    draw_ui_glyph(frame, *tpl_flower, flower, dark_ink);
    CHECK(vision.flowers_open(frame.view()));
    CHECK(vision.menu_stage(frame.view()) == std::optional<std::string>("flowers"));
    CHECK(vision.menu_stage(scale_brightness_bgr(frame, 0.65, 90.0).view()) == std::optional<std::string>("flowers"));

    // 收回花卡后的淡入过渡态（褪色黄下划线与褪色黄盘 + 深色花形）仍应判定为 flowers。
    frame.fill_rect_bgr(petit::Rect{plant.x - 18, plant.y + 15, 36, 6}, 89, 178, 195);
    draw_filled_ellipse_bgr(frame, flower, 24, 24, 88, 190, 193);
    draw_ui_glyph(frame, *tpl_flower, flower, std::array<std::uint8_t, 3>{55, 78, 92});
    CHECK(vision.menu_stage(frame.view()) == std::optional<std::string>("flowers"));
}

void test_slow_tab_transitions_and_fresh_retry_coordinates_pr1508() {
    const auto res_root = find_repo_resource_root();
    CHECK(!res_root.empty());
    if (res_root.empty()) return;

    const auto ui_dir = res_root / "data" / "flower_ui";
    const auto tpl_plant = petit::flower_detail::load_npy_gray8(ui_dir / "plant.npy");
    const auto tpl_flower = petit::flower_detail::load_npy_gray8(ui_dir / "flower.npy");
    const auto tpl_selector = petit::flower_detail::load_npy_gray8(ui_dir / "selector.npy");
    CHECK(tpl_plant.has_value() && tpl_flower.has_value() && tpl_selector.has_value());
    if (!tpl_plant || !tpl_flower || !tpl_selector) return;

    const petit::Point plant_a{797, 545};
    const petit::Point plant_moved{798, 517};
    const petit::Point flower_pt{265, 578};
    const petit::Point selector_pt{1230, 131};
    const std::array<std::uint8_t, 3> white_ink{217, 250, 255};
    const std::array<std::uint8_t, 3> dark_ink{50, 71, 90};

    auto make_scene = [&](std::string_view kind, petit::Point plant_pos = petit::Point{797, 545}, bool with_flower_btn = true) {
        petit::Image img(1280, 720, petit::PixelFormat::BGR24);
        img.fill_bgr(202, 218, 223);
        if (kind == "loading") return img;
        draw_ui_glyph(img, *tpl_selector, selector_pt, white_ink, std::array<std::uint8_t, 3>{63, 69, 71});
        draw_ui_glyph(img, *tpl_plant, plant_pos, white_ink);
        if (kind == "items") return img;
        img.fill_rect_bgr(petit::Rect{plant_pos.x - 18, plant_pos.y + 15, 36, 6}, 95, 231, 255);
        if (kind == "plants") {
            if (with_flower_btn) draw_ui_glyph(img, *tpl_flower, flower_pt, white_ink);
            return img;
        }
        draw_filled_ellipse_bgr(img, flower_pt, 24, 24, 95, 231, 255);
        draw_ui_glyph(img, *tpl_flower, flower_pt, dark_ink);
        return img;
    };

    const petit::Image f_items = make_scene("items", plant_a);
    const petit::Image f_items_moved = make_scene("items", plant_moved);
    const petit::Image f_plants = make_scene("plants", plant_moved);
    const petit::Image f_plants_no_btn = make_scene("plants", plant_moved, false);
    const petit::Image f_flowers = make_scene("flowers", plant_moved);
    const petit::Image f_loading = make_scene("loading");

    struct FakeClock final : public petit::IClock {
        double t = 0.0;
        double now_s() const override { return t; }
        void sleep_s(double s) override { t += std::max(0.0, s); }
    };
    struct RecTouch final : public petit::ITouchBackend {
        std::vector<petit::Point> clicks;
        bool touch_down(int, int, int, int = 1) override { return true; }
        bool touch_move(int, int, int, int = 1) override { return true; }
        bool touch_up(int) override { return true; }
        bool click(int x, int y, int = 0, int = 1) override {
            clicks.push_back({x, y});
            return true;
        }
        bool swipe(int, int, int, int, int, int = 0, int = 1) override { return true; }
    };
    struct SeqFrames final : public petit::IFrameSource {
        explicit SeqFrames(std::vector<petit::Image> s,
                           int stop_idx = -1,
                           bool* stop_ptr = nullptr)
            : seq(std::move(s)), stop_on_idx(stop_idx), stop_flag(stop_ptr) {}
        std::vector<petit::Image> seq;
        std::size_t idx = 0;
        int stop_on_idx = -1;
        bool* stop_flag = nullptr;
        petit::Result<petit::Image> capture() override {
            if (stop_flag != nullptr && stop_on_idx >= 0 && static_cast<int>(idx) == stop_on_idx) {
                *stop_flag = true;
            }
            if (seq.empty()) return petit::Result<petit::Image>::failure("empty");
            const std::size_t i = std::min(idx, seq.size() - 1);
            ++idx;
            return petit::Result<petit::Image>::success(seq[i].clone());
        }
    };

    petit::ResourceResolver resolver(res_root, res_root.parent_path());
    auto near_pt = [](petit::Point a, petit::Point b) {
        return std::abs(a.x - b.x) <= 2 && std::abs(a.y - b.y) <= 2;
    };

    // 1. 慢速切换过渡（点击后出现原页签和空白过渡帧）不得重复点击。
    {
        FakeClock clk;
        RecTouch touch;
        petit::TouchGuard guard(touch, petit::capability_for_backend(petit::BackendMode::Shizuku));
        petit::CoordMapper mapper(1280, 720);
        SeqFrames frames{{f_items, f_items, f_loading, f_plants, f_plants, f_flowers}};
        petit::TaskContext ctx{};
        ctx.frames = &frames;
        ctx.touch = &guard;
        ctx.clock = &clk;
        ctx.mapper = &mapper;
        ctx.resolver = &resolver;
        petit::flower_place_detail::FlowerPlacementRunner runner(ctx, {});
        CHECK(runner.load_vision_from_resolver(resolver));
        const auto out = runner.open_flowers_for_test(f_items.clone(), false);
        CHECK(!out.empty());
        CHECK(touch.clicks.size() == 2u);
        if (touch.clicks.size() == 2u) {
            CHECK(near_pt(touch.clicks[0], plant_a));
            CHECK(near_pt(touch.clicks[1], flower_pt));
        }
    }

    // 2. 重试使用最新坐标，且「植物」与「花卉栏」拥有各自独立的 2 次重试预算（各最多点 3 次）。
    {
        FakeClock clk;
        RecTouch touch;
        petit::TouchGuard guard(touch, petit::capability_for_backend(petit::BackendMode::Shizuku));
        petit::CoordMapper mapper(1280, 720);
        SeqFrames frames{{
            f_items, f_items, f_items,
            f_items_moved, f_items_moved, f_items_moved, f_items_moved,
            f_plants, f_plants, f_plants, f_plants, f_plants, f_plants, f_plants,
            f_flowers,
        }};
        petit::TaskContext ctx{};
        ctx.frames = &frames;
        ctx.touch = &guard;
        ctx.clock = &clk;
        ctx.mapper = &mapper;
        ctx.resolver = &resolver;
        petit::flower_place_detail::FlowerPlacementRunner runner(ctx, {});
        CHECK(runner.load_vision_from_resolver(resolver));
        (void)runner.open_flowers_for_test(f_items.clone(), false);
        CHECK(touch.clicks.size() == 6u);
        if (touch.clicks.size() == 6u) {
            CHECK(near_pt(touch.clicks[0], plant_a));
            CHECK(near_pt(touch.clicks[1], plant_moved));
            CHECK(near_pt(touch.clicks[2], plant_moved));
            CHECK(near_pt(touch.clicks[3], flower_pt));
            CHECK(near_pt(touch.clicks[4], flower_pt));
            CHECK(near_pt(touch.clicks[5], flower_pt));
        }
    }

    // 3. 持续未切换时在失败页签按对应中文提示中止，点击次数为 3。
    for (const auto& [init_frame, expected_kw, expected_pt] : std::vector<std::tuple<petit::Image, std::string, petit::Point>>{
             {f_items, "植物", plant_a},
             {f_plants, "花卉栏", flower_pt},
         }) {
        FakeClock clk;
        RecTouch touch;
        petit::TouchGuard guard(touch, petit::capability_for_backend(petit::BackendMode::Shizuku));
        petit::CoordMapper mapper(1280, 720);
        SeqFrames frames{std::vector<petit::Image>(12, init_frame)};
        petit::TaskContext ctx{};
        ctx.frames = &frames;
        ctx.touch = &guard;
        ctx.clock = &clk;
        ctx.mapper = &mapper;
        ctx.resolver = &resolver;
        petit::flower_place_detail::FlowerPlacementRunner runner(ctx, {});
        CHECK(runner.load_vision_from_resolver(resolver));
        bool threw = false;
        try {
            (void)runner.open_flowers_for_test(init_frame.clone(), false);
        } catch (const petit::flower_place_detail::PlacementFailure& e) {
            threw = true;
            CHECK(std::string(e.what()).find(expected_kw) != std::string::npos);
        }
        CHECK(threw);
        CHECK(touch.clicks.size() == 3u);
        for (const auto& pt : touch.clicks) {
            CHECK(near_pt(pt, expected_pt));
        }
    }

    // 4. 切换后未确认或退回其他分类/丢失按钮：绝不复用旧坐标，仅点 1 次即报错停止。
    for (const auto& last_frame : {f_loading, f_items, f_plants_no_btn}) {
        FakeClock clk;
        RecTouch touch;
        petit::TouchGuard guard(touch, petit::capability_for_backend(petit::BackendMode::Shizuku));
        petit::CoordMapper mapper(1280, 720);
        SeqFrames frames{{f_plants, f_plants, f_plants, last_frame}};
        petit::TaskContext ctx{};
        ctx.frames = &frames;
        ctx.touch = &guard;
        ctx.clock = &clk;
        ctx.mapper = &mapper;
        ctx.resolver = &resolver;
        petit::flower_place_detail::FlowerPlacementRunner runner(ctx, {});
        CHECK(runner.load_vision_from_resolver(resolver));
        bool threw = false;
        try {
            (void)runner.open_flowers_for_test(f_plants.clone(), false);
        } catch (const petit::flower_place_detail::PlacementFailure&) {
            threw = true;
        }
        CHECK(threw);
        CHECK(touch.clicks.size() == 1u);
    }

    // 5. 等待页签切换确认中途被外部停止：立即中止，不再重试第二次点击。
    {
        FakeClock clk;
        RecTouch touch;
        petit::TouchGuard guard(touch, petit::capability_for_backend(petit::BackendMode::Shizuku));
        petit::CoordMapper mapper(1280, 720);
        bool stopped = false;
        SeqFrames frames({f_items, f_items, f_items}, 2, &stopped);
        petit::TaskContext ctx{};
        ctx.frames = &frames;
        ctx.touch = &guard;
        ctx.clock = &clk;
        ctx.mapper = &mapper;
        ctx.resolver = &resolver;
        ctx.is_stopping = [&]() { return stopped; };
        petit::flower_place_detail::FlowerPlacementRunner runner(ctx, {});
        CHECK(runner.load_vision_from_resolver(resolver));
        bool threw_stop = false;
        try {
            (void)runner.open_flowers_for_test(f_items.clone(), false);
        } catch (const petit::flower_place_detail::PlacementStopped&) {
            threw_stop = true;
        }
        CHECK(threw_stop);
        CHECK(touch.clicks.size() == 1u);
    }
}

void append_le16(std::vector<std::uint8_t>& buf, std::uint16_t v) {
    buf.push_back(static_cast<std::uint8_t>(v & 0xFFu));
    buf.push_back(static_cast<std::uint8_t>((v >> 8u) & 0xFFu));
}

void append_le32(std::vector<std::uint8_t>& buf, std::uint32_t v) {
    buf.push_back(static_cast<std::uint8_t>(v & 0xFFu));
    buf.push_back(static_cast<std::uint8_t>((v >> 8u) & 0xFFu));
    buf.push_back(static_cast<std::uint8_t>((v >> 16u) & 0xFFu));
    buf.push_back(static_cast<std::uint8_t>((v >> 24u) & 0xFFu));
}

std::vector<std::uint8_t> build_synthetic_flower_bpbk(const std::vector<std::array<float, 128>>& rows) {
    std::vector<std::uint8_t> out;
    out.push_back('B');
    out.push_back('P');
    out.push_back('B');
    out.push_back('K');
    append_le32(out, petit::BackpackPrototypeBank::kFormatVersion);
    append_le32(out, static_cast<std::uint32_t>(rows.size()));
    append_le32(out, static_cast<std::uint32_t>(petit::BackpackPrototypeBank::kEmbedDim));
    append_le32(out, 0u);
    for (const auto& row : rows) {
        for (float f : row) {
            append_le16(out, petit::BackpackPrototypeBank::fp32_to_fp16(f));
        }
    }
    return out;
}

std::array<float, 128> make_flower_test_proto(int class_idx) {
    std::array<float, 128> v{};
    if (class_idx == 5) {
        // 故意令 class 5 与 class 4 余弦 = 0.95，用于精准覆测相似花苞的 margin 不足回退路径。
        v[4] = 0.95f;
        v[5] = std::sqrt(1.0f - 0.95f * 0.95f);
        return v;
    }
    const int axis = class_idx % 128;
    v[static_cast<std::size_t>(axis)] = (class_idx < 128) ? 1.0f : -1.0f;
    return v;
}

petit::Image render_flower_card80_from_icon(const petit::flower_detail::NpyArray& icons,
                                            int icon_idx,
                                            int dx = 0,
                                            int dy = 0,
                                            double brightness = 1.0) {
    petit::Image tile(80, 80, petit::PixelFormat::BGR24);
    tile.fill_bgr(75, 84, 92); // 正常暖灰褐花卡底色（通过 card_boxes 过滤条件）
    const std::size_t tile_bytes = 32u * 32u * 3u;
    petit::ImageView src(icons.raw.data() + static_cast<std::size_t>(icon_idx) * tile_bytes,
                         32, 32, 3, 32 * 3);
    const petit::Image scaled = petit::resize(src, 69, 69, petit::InterpMode::Bilinear);
    const int x0 = 5 + dx;
    const int y0 = 5 + dy;
    for (int y = 0; y < 69; ++y) {
        const int ty = y0 + y;
        if (ty < 0 || ty >= 80) continue;
        const std::uint8_t* srow = scaled.row(y);
        for (int x = 0; x < 69; ++x) {
            const int tx = x0 + x;
            if (tx < 0 || tx >= 80) continue;
            const auto b = static_cast<std::uint8_t>(std::clamp(
                static_cast<int>(std::lround(static_cast<double>(srow[x * 3 + 0]) * brightness)), 0, 255));
            const auto g = static_cast<std::uint8_t>(std::clamp(
                static_cast<int>(std::lround(static_cast<double>(srow[x * 3 + 1]) * brightness)), 0, 255));
            const auto r = static_cast<std::uint8_t>(std::clamp(
                static_cast<int>(std::lround(static_cast<double>(srow[x * 3 + 2]) * brightness)), 0, 255));
            tile.set_bgr(tx, ty, b, g, r);
        }
    }
    return tile;
}

void blit_card80_to_dock(petit::Image& frame, const petit::Image& card80, int x0, int y0) {
    for (int y = 0; y < 80; ++y) {
        for (int x = 0; x < 80; ++x) {
            const auto* p = card80.ptr(x, y);
            frame.set_bgr(x0 + x, y0 + y, p[0], p[1], p[2]);
        }
    }
}

void test_flower_vision_legacy_parity_without_recognizer() {
    const auto res_root = find_repo_resource_root();
    CHECK(!res_root.empty());
    if (res_root.empty()) return;

    const auto icons = petit::flower_detail::load_npy_file(res_root / "data" / "flower_inventory" / "icons.npy");
    CHECK(icons.has_value());
    if (!icons) return;

    petit::ResourceResolver resolver(res_root, res_root.parent_path());
    petit::FlowerVision vision(1.0, 1.0);
    CHECK(vision.load_from_resolver(resolver));
    CHECK(vision.item_recognizer() == nullptr);
    CHECK(!vision.flower_bank_loaded());

    const std::array<int, 6> sample_indices = {0, 1, 14, 15, 184, 185};
    for (int idx : sample_indices) {
        const petit::Image tile = render_flower_card80_from_icon(*icons, idx);
        const auto hit = vision.identify_tile(tile);
        CHECK(hit.has_value() && *hit == idx);
    }

    // 同步验证 stacks() 在无识别器时的 2*i=花苞 / 2*i+1=花株 原生映射。
    petit::Image frame(1280, 720, petit::PixelFormat::BGR24);
    frame.fill_bgr(40, 60, 50);
    blit_card80_to_dock(frame, render_flower_card80_from_icon(*icons, 14), 120, 604);
    blit_card80_to_dock(frame, render_flower_card80_from_icon(*icons, 15), 220, 604);
    const auto st = vision.stacks(frame.view());
    CHECK(st.size() == 2u);
    if (st.size() == 2u) {
        CHECK(st[0].name == vision.names()[7] && st[0].bud);
        CHECK(st[1].name == vision.names()[7] && !st[1].bud);
    }
}

void test_flower_vision_neural_fast_path_parity_and_fallback() {
    const auto res_root = find_repo_resource_root();
    CHECK(!res_root.empty());
    if (res_root.empty()) return;

    const auto icons = petit::flower_detail::load_npy_file(res_root / "data" / "flower_inventory" / "icons.npy");
    CHECK(icons.has_value());
    if (!icons) return;

    // 1. 门限选择校验：NCNN (0.85, 0.025) vs 非 NCNN/ORT (0.88, 0.030)
    const auto ncnn_opts =
        petit::FlowerVision::make_flower_bank_match_options(petit::ActiveExecutionProvider::Ncnn);
    const auto cpu_opts =
        petit::FlowerVision::make_flower_bank_match_options(petit::ActiveExecutionProvider::Cpu);
    const auto xnn_opts =
        petit::FlowerVision::make_flower_bank_match_options(petit::ActiveExecutionProvider::Xnnpack);
    CHECK(std::abs(ncnn_opts.min_top1_cos - 0.85f) < 1e-6f);
    CHECK(std::abs(ncnn_opts.min_margin - 0.025f) < 1e-6f);
    CHECK(std::abs(cpu_opts.min_top1_cos - 0.88f) < 1e-6f);
    CHECK(std::abs(cpu_opts.min_margin - 0.030f) < 1e-6f);
    CHECK(std::abs(xnn_opts.min_top1_cos - 0.88f) < 1e-6f);
    CHECK(std::abs(xnn_opts.min_margin - 0.030f) < 1e-6f);

    petit::ResourceResolver resolver(res_root, res_root.parent_path());
    petit::FlowerVision vision(1.0, 1.0);
    CHECK(vision.load_from_resolver(resolver));
    const int num_classes = static_cast<int>(vision.names().size() * 2u);
    CHECK(num_classes == 186);

    // 2. 类别数不匹配必须拒收并保持 flower_bank_ 为空
    {
        std::vector<std::array<float, 128>> bad_rows(10u);
        for (int i = 0; i < 10; ++i) bad_rows[static_cast<std::size_t>(i)] = make_flower_test_proto(i);
        petit::BackpackPrototypeBank bad_bank;
        CHECK(bad_bank.load_bank_bytes(build_synthetic_flower_bpbk(bad_rows)).ok());
        CHECK(!vision.set_flower_bank(std::move(bad_bank)));
        CHECK(!vision.flower_bank_loaded());
    }

    // 构造合法 186 类原型矩阵与对齐 catalog
    std::vector<std::array<float, 128>> rows(static_cast<std::size_t>(num_classes));
    for (int i = 0; i < num_classes; ++i) {
        rows[static_cast<std::size_t>(i)] = make_flower_test_proto(i);
    }
    const auto bpbk_bytes = build_synthetic_flower_bpbk(rows);

    // 3. catalog 花名错位必须拒收并保持 flower_bank_ 为空
    {
        petit::JsonValue bad_cat = petit::JsonValue::array();
        for (int k = 0; k < num_classes; ++k) {
            petit::JsonValue item = petit::JsonValue::object();
            item.set("idx", k);
            // 故意调换 idx=0 的花名
            const std::size_t name_i = (k == 0) ? 1u : static_cast<std::size_t>(k / 2);
            item.set("n", vision.names()[name_i]);
            item.set("bud", (k % 2 == 0) ? 1 : 0);
            bad_cat.push_back(std::move(item));
        }
        petit::BackpackPrototypeBank bad_cat_bank;
        CHECK(bad_cat_bank.load_bank_bytes(bpbk_bytes).ok());
        CHECK(bad_cat_bank.load_catalog_json(bad_cat.dump()).ok());
        CHECK(!vision.set_flower_bank(std::move(bad_cat_bank)));
        CHECK(!vision.flower_bank_loaded());
    }

    // 4. 合法 186 类原型库 + 2*i=bud / 2*i+1=bloom 对齐 catalog 加载成功
    petit::JsonValue ok_cat = petit::JsonValue::array();
    for (int k = 0; k < num_classes; ++k) {
        petit::JsonValue item = petit::JsonValue::object();
        item.set("idx", k);
        item.set("n", vision.names()[static_cast<std::size_t>(k / 2)]);
        item.set("bud", (k % 2 == 0) ? 1 : 0);
        ok_cat.push_back(std::move(item));
    }
    petit::BackpackPrototypeBank flower_bank;
    CHECK(flower_bank.load_bank_bytes(bpbk_bytes).ok());
    CHECK(flower_bank.load_catalog_json(ok_cat.dump()).ok());
    CHECK(vision.set_flower_bank(std::move(flower_bank)));
    CHECK(vision.flower_bank_loaded());

    // 5. 挂载伪推理桩：验证快路径命中、奇偶花苞/花株一致性、Uncertain 与熔断无缝回退 icons.npy
    petit::BackpackItemRecognizer rec;
    std::array<float, 128> hook_emb = make_flower_test_proto(14);
    bool hook_ok = true;
    int hook_calls = 0;
    rec.set_infer_hook_for_test([&](const float* /*in*/,
                                    std::vector<float>& emb_out,
                                    std::vector<float>& quality_out,
                                    std::vector<float>& state_out,
                                    std::string& err_out) -> bool {
        ++hook_calls;
        if (!hook_ok) {
            err_out = "simulated_flower_infer_error";
            return false;
        }
        emb_out.assign(hook_emb.begin(), hook_emb.end());
        quality_out = {4.0f, 0.0f, 0.0f, 0.0f, 0.0f};
        state_out = {0.0f, 0.0f, 0.0f, 0.0f};
        return true;
    });
    vision.set_item_recognizer(&rec);

    // 5a. 纯灰底卡无法被 1656-D 匹配，但神经网络快路径应直接命中并严格映射 2*i=bud / 2*i+1=bloom
    petit::Image blank_card(80, 80, petit::PixelFormat::BGR24);
    blank_card.fill_bgr(75, 84, 92);
    petit::Image dock_frame(1280, 720, petit::PixelFormat::BGR24);
    dock_frame.fill_bgr(40, 60, 50);
    blit_card80_to_dock(dock_frame, blank_card, 120, 604);

    hook_emb = make_flower_test_proto(14); // 2*7 + 0 -> bud
    CHECK(vision.identify_tile(blank_card) == std::optional<int>(14));
    {
        const auto st = vision.stacks(dock_frame.view());
        CHECK(st.size() == 1u);
        if (st.size() == 1u) {
            CHECK(st[0].name == vision.names()[7] && st[0].bud);
        }
    }

    hook_emb = make_flower_test_proto(185); // 2*92 + 1 -> bloom
    CHECK(vision.identify_tile(blank_card) == std::optional<int>(185));
    {
        const auto st = vision.stacks(dock_frame.view());
        CHECK(st.size() == 1u);
        if (st.size() == 1u) {
            CHECK(st[0].name == vision.names()[92] && !st[0].bud);
        }
    }

    // 5b. 低余弦 Uncertain -> 无缝回退 icons.npy 识别真实花卡（idx=0）
    const petit::Image real_tile_0 = render_flower_card80_from_icon(*icons, 0);
    hook_emb.fill(0.0f);
    hook_emb[100] = 0.70f;
    hook_emb[101] = std::sqrt(1.0f - 0.70f * 0.70f); // 对所有正交基最大余弦 0.714 < 0.88 -> Uncertain
    const int calls_before_low_cos = hook_calls;
    CHECK(vision.identify_tile(real_tile_0) == std::optional<int>(0));
    CHECK(hook_calls == calls_before_low_cos + 1);

    // 5c. 高余弦但 margin 不足 Uncertain（落在 class 4 与 class 5 之间，margin < 0.030）-> 回退 icons.npy 返回 0，
    //     并在开启视觉遥测时经 observe_external_bank_match 上报 flower_uncertain。
    petit::perception::onnx::VisionTelemetryObserver flower_telem;
    double flower_now_s = 50.0;
    std::vector<std::string> flower_shots;
    flower_telem.set_clock(
        [](void* ctx) noexcept -> double { return *static_cast<const double*>(ctx); },
        &flower_now_s);
    flower_telem.set_emitter(
        petit::common::ProtocolEmitter([&](std::string_view line) { flower_shots.emplace_back(line); }));
    flower_telem.set_enabled(true);
    rec.set_telemetry_observer(&flower_telem);

    hook_emb.fill(0.0f);
    const auto p4 = make_flower_test_proto(4);
    const auto p5 = make_flower_test_proto(5);
    double norm_sq = 0.0;
    for (std::size_t d = 0; d < 128u; ++d) {
        hook_emb[d] = 0.52f * p4[d] + 0.48f * p5[d];
        norm_sq += static_cast<double>(hook_emb[d]) * static_cast<double>(hook_emb[d]);
    }
    const float inv_norm = static_cast<float>(1.0 / std::sqrt(norm_sq));
    for (float& x : hook_emb) x *= inv_norm;
    const auto m_tight = vision.flower_bank().match(hook_emb.data(), cpu_opts);
    CHECK(m_tight.top1_cos >= 0.90f && m_tight.margin < 0.030f);
    CHECK(m_tight.confidence == petit::BackpackMatchConfidence::Uncertain);
    CHECK(vision.identify_tile(real_tile_0) == std::optional<int>(0));
    CHECK(flower_shots.size() == 1u);
    if (flower_shots.size() == 1u) {
        CHECK(flower_shots[0].find("\"event\":\"backpack\"") != std::string::npos);
        CHECK(flower_shots[0].find("\"stage\":\"flower_uncertain\"") != std::string::npos);
        CHECK(flower_shots[0].find("model:flower_dock_bank|var:mobile_exp|reason:hard") != std::string::npos);
        CHECK(flower_shots[0].find("\"sub_source\":\"flower_dock_bank\"") != std::string::npos);
    }
    rec.set_telemetry_observer(nullptr);

    // 5d. 连续 3 次推理失败 -> 每次回退 icons.npy 返回 idx=1，并触发会话熔断；第 4 次零推理调用仍走 icons.npy
    const petit::Image real_tile_1 = render_flower_card80_from_icon(*icons, 1);
    hook_ok = false;
    const int calls_before_cb = hook_calls;
    for (int t = 0; t < 3; ++t) {
        CHECK(vision.identify_tile(real_tile_1) == std::optional<int>(1));
    }
    CHECK(rec.circuit_open());
    CHECK(hook_calls == calls_before_cb + 3);
    CHECK(vision.identify_tile(real_tile_1) == std::optional<int>(1));
    CHECK(hook_calls == calls_before_cb + 3); // 熔断后不再调用推理

    // 5e. 清空 flower_bank_ 后直接走传统路径，不调用神经网络
    rec.reset_circuit_breaker();
    hook_ok = true;
    vision.clear_flower_bank();
    CHECK(!vision.flower_bank_loaded());
    const int calls_before_cleared = hook_calls;
    CHECK(vision.identify_tile(real_tile_0) == std::optional<int>(0));
    CHECK(hook_calls == calls_before_cleared);
}

void test_flower_placement_runner_neural_wiring() {
    const auto res_root = find_repo_resource_root();
    CHECK(!res_root.empty());
    if (res_root.empty()) return;

    petit::ResourceResolver resolver(res_root, res_root.parent_path());

    // 1. coastal_ai 为空 -> 保持纯传统 icons.npy 路径
    {
        petit::TaskContext ctx{};
        ctx.resolver = &resolver;
        petit::flower_place_detail::FlowerPlacementRunner runner(ctx, {});
        CHECK(runner.load_vision_from_resolver(resolver));
        CHECK(runner.vision_for_test().item_recognizer() == nullptr);
        CHECK(!runner.vision_for_test().flower_bank_loaded());
    }

    // 2. backpack_item 常驻启用：即使 experimental_mobile_models=false，只要资源包与 ORT 运行时齐备也应自动挂载神经快路径与 flower_dock_bank
    {
        petit::CoastalAiBundle ai;
        petit::CoastalAiLoadOptions opts{};
        opts.inference = petit::InferenceConfig::from_cores(4, 2);
        opts.experimental_mobile_models = false;
        opts.lazy_load = true;
        ai.configure_lazy(resolver, opts);

        petit::TaskContext ctx{};
        ctx.resolver = &resolver;
        ctx.coastal_ai = &ai;
        petit::flower_place_detail::FlowerPlacementRunner runner(ctx, {});
        CHECK(runner.load_vision_from_resolver(resolver));
        std::error_code ec;
        const auto mobile_exp = res_root / "model" / "mobile_exp";
        const bool has_real_assets =
            petit::OrtRuntime::instance().available() &&
            std::filesystem::is_regular_file(mobile_exp / "backpack_item_bank.bin", ec) &&
            std::filesystem::is_regular_file(mobile_exp / "backpack_item_int8.onnx", ec) &&
            std::filesystem::is_regular_file(mobile_exp / "flower_dock_bank.bin", ec);
        if (has_real_assets) {
            CHECK(runner.vision_for_test().item_recognizer() != nullptr);
            CHECK(runner.vision_for_test().flower_bank_loaded());
        } else {
            CHECK(runner.vision_for_test().item_recognizer() == nullptr);
            CHECK(!runner.vision_for_test().flower_bank_loaded());
        }
    }

    // 3. 资源目录缺少 flower_dock_bank.bin 时安全回退 icons.npy
    {
        const auto tmp_dir = std::filesystem::temp_directory_path() / "petit_test_flower_nobank";
        std::error_code ec;
        std::filesystem::remove_all(tmp_dir, ec);
        std::filesystem::create_directories(tmp_dir / "data", ec);
        // 仅提供 flower_inventory / flower_ui，不含 model/mobile_exp/flower_dock_bank.bin
        std::filesystem::copy(res_root / "data" / "flower_inventory",
                              tmp_dir / "data" / "flower_inventory",
                              std::filesystem::copy_options::recursive,
                              ec);
        std::filesystem::copy(res_root / "data" / "flower_ui",
                              tmp_dir / "data" / "flower_ui",
                              std::filesystem::copy_options::recursive,
                              ec);
        petit::ResourceResolver isolated_resolver(tmp_dir, tmp_dir);
        petit::FlowerVision v(1.0, 1.0);
        CHECK(v.load_from_resolver(isolated_resolver));
        CHECK(!v.load_flower_bank(isolated_resolver));
        CHECK(!v.flower_bank_loaded());
        std::filesystem::remove_all(tmp_dir, ec);
    }
}

void test_real_flower_dock_bank_smoke_if_present() {
    const auto res_root = find_repo_resource_root();
    if (res_root.empty()) return;

    const std::filesystem::path repo_mobile_exp = res_root / "model" / "mobile_exp";
    const std::filesystem::path scratch_pack(
        R"(D:\Work\PetitMeow_Exported_Models\backpack_v31_polish\runtime_pack)");

    std::filesystem::path pack_dir;
    std::error_code ec;
    if (std::filesystem::is_regular_file(repo_mobile_exp / "flower_dock_bank.bin", ec) && !ec) {
        pack_dir = repo_mobile_exp;
    } else if (std::filesystem::is_regular_file(scratch_pack / "flower_dock_bank.bin", ec) && !ec) {
        pack_dir = scratch_pack;
    } else {
        std::cout << "[test_flower_placement] skipping real flower_dock_bank smoke (file absent)\n";
        return;
    }

    const auto bank_path = pack_dir / "flower_dock_bank.bin";
    const auto cat_path = pack_dir / "flower_dock_catalog.json";
    const auto onnx_path = pack_dir / "backpack_item_int8.onnx";

    petit::ResourceResolver resolver(res_root, res_root.parent_path());
    petit::FlowerVision vision(1.0, 1.0);
    CHECK(vision.load_from_resolver(resolver));
    CHECK(vision.load_flower_bank_files(
        bank_path,
        std::filesystem::is_regular_file(cat_path, ec) ? cat_path : std::filesystem::path{}));
    CHECK(vision.flower_bank_loaded());
    CHECK(vision.flower_bank().num_classes() == 186);

    if (!std::filesystem::is_regular_file(onnx_path, ec) || !petit::OrtRuntime::instance().available()) {
        std::cout << "[test_flower_placement] real bank verified; skipping ORT inference smoke\n";
        return;
    }

    const auto icons = petit::flower_detail::load_npy_file(res_root / "data" / "flower_inventory" / "icons.npy");
    CHECK(icons.has_value());
    if (!icons) return;

    petit::BackpackItemRecognizer rec;
    std::string err;
    const bool loaded_onnx = rec.load_onnx(onnx_path, 2, &err, petit::InferenceEp::Cpu);
    if (!loaded_onnx) {
        std::cerr << "[diag] flower real smoke load_onnx failed: " << err << "\n";
    }
    CHECK(loaded_onnx);
    if (!loaded_onnx) return;
    vision.set_item_recognizer(&rec);

    // 验证真实 INT8 模型 + 186 类 flower_dock_bank.bin 在原图与偏移+暗化扰动卡上的精确 species/bud 识别。
    const std::array<int, 10> probe_indices = {0, 1, 14, 15, 60, 61, 130, 131, 184, 185};
    int neural_direct_hits = 0;
    const auto ort_opts =
        petit::FlowerVision::make_flower_bank_match_options(rec.active_ep());
    for (int idx : probe_indices) {
        const petit::Image clean_tile = render_flower_card80_from_icon(*icons, idx);
        const auto emb = rec.extract_embedding(clean_tile.view(), petit::FlowerVision::kFlowerTileIconCrop);
        CHECK(emb.has_value());
        if (emb) {
            const auto bm = vision.flower_bank().match(emb->emb.data(), ort_opts);
            if (bm.confidence == petit::BackpackMatchConfidence::High && bm.top1_index == idx) {
                ++neural_direct_hits;
            }
        }
        CHECK(vision.identify_tile(clean_tile) == std::optional<int>(idx));

        // 含 +3px/-2px 平移与 0.90 亮度衰减的扰动卡（检验 7-view 原型鲁棒性 + 回退兜底）
        const petit::Image shifted_tile = render_flower_card80_from_icon(*icons, idx, 3, -2, 0.90);
        CHECK(vision.identify_tile(shifted_tile) == std::optional<int>(idx));
    }
    CHECK(neural_direct_hits >= 9);

    // 若仓库 resource/resource/model/mobile_exp 齐备，再验证 FlowerPlacementRunner + CoastalAiBundle 端到端自动装配。
    if (std::filesystem::is_regular_file(repo_mobile_exp / "backpack_item_bank.bin", ec) &&
        std::filesystem::is_regular_file(repo_mobile_exp / "backpack_item_int8.onnx", ec) &&
        std::filesystem::is_regular_file(repo_mobile_exp / "flower_dock_bank.bin", ec)) {
        petit::CoastalAiBundle ai;
        petit::CoastalAiLoadOptions opts{};
        opts.inference = petit::InferenceConfig::from_cores(4, 2);
        opts.inference_ep = petit::InferenceEp::Cpu;
        opts.experimental_mobile_models = false;
        opts.lazy_load = true;
        ai.configure_lazy(resolver, opts);

        petit::TaskContext ctx{};
        ctx.resolver = &resolver;
        ctx.coastal_ai = &ai;
        petit::flower_place_detail::FlowerPlacementRunner runner(ctx, {});
        CHECK(runner.load_vision_from_resolver(resolver));
        CHECK(runner.vision_for_test().item_recognizer() != nullptr);
        CHECK(runner.vision_for_test().flower_bank_loaded());
        CHECK(runner.vision_for_test().flower_bank().num_classes() == 186);

        const petit::Image shifted_bloom = render_flower_card80_from_icon(*icons, 15, 2, -2, 0.92);
        CHECK(runner.vision_for_test().identify_tile(shifted_bloom) == std::optional<int>(15));
    }
}

void test_bright_yellow_green_grass_preview_pr1788() {
    auto fill_noisy_grass = [](petit::Image& img, std::array<int, 3> base, std::uint32_t seed) {
        std::mt19937 rng(seed);
        std::uniform_int_distribution<int> dist(-4, 4);
        for (int y = 0; y < img.height(); ++y) {
            for (int x = 0; x < img.width(); ++x) {
                const auto ch = [&](int idx) -> std::uint8_t {
                    return static_cast<std::uint8_t>(std::clamp(base[idx] + dist(rng), 0, 255));
                };
                img.set_bgr(x, y, ch(0), ch(1), ch(2));
            }
        }
    };
    auto draw_rect_border = [](petit::Image& img, int x0, int y0, int x1, int y1, int thick,
                               std::array<std::uint8_t, 3> col) {
        for (int t = 0; t < thick; ++t) {
            for (int x = x0 + t; x <= x1 - t; ++x) {
                if (x >= 0 && x < img.width()) {
                    if (y0 + t >= 0 && y0 + t < img.height()) img.set_bgr(x, y0 + t, col[0], col[1], col[2]);
                    if (y1 - t >= 0 && y1 - t < img.height()) img.set_bgr(x, y1 - t, col[0], col[1], col[2]);
                }
            }
            for (int y = y0 + t; y <= y1 - t; ++y) {
                if (y >= 0 && y < img.height()) {
                    if (x0 + t >= 0 && x0 + t < img.width()) img.set_bgr(x0 + t, y, col[0], col[1], col[2]);
                    if (x1 - t >= 0 && x1 - t < img.width()) img.set_bgr(x1 - t, y, col[0], col[1], col[2]);
                }
            }
        }
    };

    const std::array<std::pair<petit::Point, std::pair<double, double>>, 2> cases = {{
        {petit::Point{612, 205}, {46.0, 42.0}},
        {petit::Point{567, 244}, {46.0, 46.0}},
    }};
    for (const auto& [pt, wh] : cases) {
        petit::FlowerGrid grid{pt, {wh.first, 0.0}, {0.0, wh.second}, 0.0};
        const int hw = static_cast<int>(std::lround(wh.first / 2.0));
        const int hh = static_cast<int>(std::lround(wh.second / 2.0));

        // 1. 纯草地与亮草斑不得误检
        petit::Image plain(1280, 720, petit::PixelFormat::BGR24);
        fill_noisy_grass(plain, {40, 172, 142}, 1788u);
        CHECK(!petit::flower_preview_center(plain.view(), pt, grid, false).has_value());
        plain.fill_rect_bgr(petit::Rect{pt.x - 8, pt.y - 8, 17, 17}, 45, 214, 148);
        CHECK(!petit::flower_preview_center(plain.view(), pt, grid, false).has_value());

        // 2. 半透明绿框 + 2px 亮绿边框 -> 命中绿框，且不误报红框与邻格
        petit::Image ok_img(1280, 720, petit::PixelFormat::BGR24);
        fill_noisy_grass(ok_img, {40, 172, 142}, 1789u);
        ok_img.fill_rect_bgr(petit::Rect{pt.x - hw, pt.y - hh, 2 * hw + 1, 2 * hh + 1}, 45, 200, 148);
        draw_rect_border(ok_img, pt.x - hw, pt.y - hh, pt.x + hw, pt.y + hh, 2, {52, 224, 156});
        const auto hit = petit::flower_preview_center(ok_img.view(), pt, grid, false);
        CHECK(hit.has_value() && std::abs(hit->x - pt.x) <= 2 && std::abs(hit->y - pt.y) <= 2);
        CHECK(!petit::flower_preview_center(ok_img.view(), pt, grid, true).has_value());
        CHECK(!petit::flower_preview_center(ok_img.view(), grid.point(1, 0), grid, false).has_value());

        // 3. 缺底边或实心亮绿块拒绝
        petit::Image broken = ok_img.clone();
        broken.fill_rect_bgr(petit::Rect{pt.x - hw, pt.y + hh - 3, 2 * hw + 1, 5}, 40, 172, 142);
        CHECK(!petit::flower_preview_center(broken.view(), pt, grid, false).has_value());

        petit::Image solid(1280, 720, petit::PixelFormat::BGR24);
        fill_noisy_grass(solid, {40, 172, 142}, 1790u);
        solid.fill_rect_bgr(petit::Rect{pt.x - hw, pt.y - hh, 2 * hw + 1, 2 * hh + 1}, 48, 220, 145);
        CHECK(!petit::flower_preview_center(solid.view(), pt, grid, false).has_value());

        // 4. 红色障碍框仍准确区分
        petit::Image red_img(1280, 720, petit::PixelFormat::BGR24);
        fill_noisy_grass(red_img, {40, 172, 142}, 1791u);
        red_img.fill_rect_bgr(petit::Rect{pt.x - hw, pt.y - hh, 2 * hw + 1, 2 * hh + 1}, 89, 117, 205);
        draw_rect_border(red_img, pt.x - hw, pt.y - hh, pt.x + hw, pt.y + hh, 2, {50, 73, 206});
        CHECK(!petit::flower_preview_center(red_img.view(), pt, grid, false).has_value());
        CHECK(petit::flower_preview_center(red_img.view(), pt, grid, true).has_value());
    }

    // 5. 底部阴影区 (y=640) 亮草绿框
    {
        const petit::Point pt{612, 640};
        petit::FlowerGrid grid{pt, {46.0, 0.0}, {0.0, 44.0}, 0.0};
        petit::Image bot(1280, 720, petit::PixelFormat::BGR24);
        fill_noisy_grass(bot, {20, 112, 92}, 1792u);
        bot.fill_rect_bgr(petit::Rect{pt.x - 23, pt.y - 22, 47, 45}, 24, 136, 96);
        draw_rect_border(bot, pt.x - 23, pt.y - 22, pt.x + 23, pt.y + 22, 2, {32, 152, 102});
        const auto hit = petit::flower_preview_center(bot.view(), pt, grid, false);
        CHECK(hit.has_value() && std::abs(hit->x - pt.x) <= 2 && std::abs(hit->y - pt.y) <= 2);
    }
}

void test_level_ten_bright_bg_and_confirm_retries_pr1793() {
    const auto res_root = find_repo_resource_root();
    CHECK(!res_root.empty());
    if (res_root.empty()) return;

    const auto ui_dir = res_root / "data" / "flower_ui";
    const auto tpl_plant = petit::flower_detail::load_npy_gray8(ui_dir / "plant.npy");
    const auto tpl_ten = petit::flower_detail::load_npy_gray8(ui_dir / "ten.npy");
    const auto tpl_selector = petit::flower_detail::load_npy_gray8(ui_dir / "selector.npy");
    const auto digits_arr = petit::flower_detail::load_npy_file(ui_dir / "digits.npy");
    const auto labels_arr = petit::flower_detail::load_npy_file(ui_dir / "labels.npy");
    CHECK(tpl_plant && tpl_ten && tpl_selector && digits_arr && labels_arr);
    if (!tpl_plant || !tpl_ten || !tpl_selector || !digits_arr || !labels_arr) return;

    petit::ResourceResolver resolver(res_root, res_root.parent_path());
    petit::FlowerVision vision(1.0, 1.0);
    CHECK(vision.load_from_resolver(resolver));

    const petit::Point sel_pt{1230, 131};
    const petit::Point ten_pt{1170, 131};
    const petit::Point plant_pt{797, 517};
    const std::array<std::uint8_t, 3> white_ink{217, 250, 255};

    auto draw_level_glyph = [](petit::Image& frame,
                               const petit::Image& glyph,
                               petit::Point center,
                               std::array<std::uint8_t, 3> ink,
                               double halo_factor = 0.78) {
        const int w = glyph.width();
        const int h = glyph.height();
        const int x0 = center.x - w / 2;
        const int y0 = center.y - h / 2;
        for (int y = 0; y < h; ++y) {
            const int py = y0 + y;
            if (py < 0 || py >= frame.height()) continue;
            for (int x = 0; x < w; ++x) {
                const int px = x0 + x;
                if (px < 0 || px >= frame.width()) continue;
                const bool fg = glyph.row(y)[x] > 127u;
                if (fg) continue;
                bool near_fg = false;
                for (int dy = -1; dy <= 1 && !near_fg; ++dy) {
                    for (int dx = -1; dx <= 1 && !near_fg; ++dx) {
                        const int ny = y + dy;
                        const int nx = x + dx;
                        if (ny >= 0 && ny < h && nx >= 0 && nx < w && glyph.row(ny)[nx] > 127u) {
                            near_fg = true;
                        }
                    }
                }
                if (near_fg) {
                    const std::uint8_t* p = frame.row(py) + px * 3;
                    frame.set_bgr(px, py,
                                  static_cast<std::uint8_t>(std::lround(p[0] * halo_factor)),
                                  static_cast<std::uint8_t>(std::lround(p[1] * halo_factor)),
                                  static_cast<std::uint8_t>(std::lround(p[2] * halo_factor)));
                }
            }
        }
        for (int y = 0; y < h; ++y) {
            const int py = y0 + y;
            if (py < 0 || py >= frame.height()) continue;
            for (int x = 0; x < w; ++x) {
                const int px = x0 + x;
                if (px < 0 || px >= frame.width()) continue;
                if (glyph.row(y)[x] > 127u) {
                    frame.set_bgr(px, py, ink[0], ink[1], ink[2]);
                }
            }
        }
    };

    // 1. 浅黄白亮背景：mask 和 highlights 均被亮背景冲淡，anchored bright_bg 兜底必须命中 "10层"
    petit::Image bright_ten(1280, 720, petit::PixelFormat::BGR24);
    bright_ten.fill_bgr(195, 232, 245);
    draw_ui_glyph(bright_ten, *tpl_selector, sel_pt, white_ink, std::array<std::uint8_t, 3>{63, 69, 71});
    draw_level_glyph(bright_ten, *tpl_ten, ten_pt, {215, 248, 254}, 0.78);
    const auto matched_ten = vision.button(bright_ten.view(), "ten");
    CHECK(matched_ten.has_value() && std::abs(matched_ten->x - ten_pt.x) <= 1 && std::abs(matched_ten->y - ten_pt.y) <= 1);
    CHECK(vision.last_ten_scores().count("bright_bg") && vision.last_ten_scores().at("bright_bg") >= 0.74);

    // 2. 缺失 selector 锚点或字形偏移出锚定带时拒绝
    petit::Image no_sel(1280, 720, petit::PixelFormat::BGR24);
    no_sel.fill_bgr(195, 232, 245);
    draw_level_glyph(no_sel, *tpl_ten, ten_pt, {215, 248, 254}, 0.78);
    CHECK(!vision.button(no_sel.view(), "ten").has_value());

    petit::Image shifted(1280, 720, petit::PixelFormat::BGR24);
    shifted.fill_bgr(195, 232, 245);
    draw_ui_glyph(shifted, *tpl_selector, sel_pt, white_ink, std::array<std::uint8_t, 3>{63, 69, 71});
    draw_level_glyph(shifted, *tpl_ten, petit::Point{1105, 175}, {215, 248, 254}, 0.78);
    CHECK(!vision.button(shifted.view(), "ten").has_value());

    // 3. 构造单位数 "9层"（甚至在左侧 "1" 槽伪造干扰竖条）必须被 ten_digits_present 拒绝
    petit::Image single_9(tpl_ten->width(), tpl_ten->height(), petit::PixelFormat::Gray8, 0);
    for (int y = 0; y < tpl_ten->height(); ++y) {
        for (int x = 25; x < tpl_ten->width(); ++x) {
            single_9.row(y)[x] = tpl_ten->row(y)[x];
        }
    }
    int idx9 = -1;
    for (std::size_t k = 0; k < labels_arr->shape[0]; ++k) {
        std::int32_t lbl = 0;
        std::memcpy(&lbl, labels_arr->raw.data() + k * 4, 4);
        if (lbl == 9) {
            idx9 = static_cast<int>(k);
            break;
        }
    }
    CHECK(idx9 >= 0);
    if (idx9 >= 0) {
        petit::Image d9(8, 12, petit::PixelFormat::Gray8, 0);
        for (int p = 0; p < 96; ++p) {
            d9.data()[p] = (digits_arr->raw[static_cast<std::size_t>(idx9) * 96 + p] > 140u) ? 255u : 0u;
        }
        const petit::Image d9_scaled = petit::resize(d9.view(), 10, 14, petit::InterpMode::Nearest);
        for (int y = 0; y < 14 && 4 + y < single_9.height(); ++y) {
            for (int x = 0; x < 10 && 13 + x < single_9.width(); ++x) {
                single_9.row(4 + y)[13 + x] = d9_scaled.row(y)[x];
            }
        }
        petit::Image frame_9(1280, 720, petit::PixelFormat::BGR24);
        frame_9.fill_bgr(195, 232, 245);
        draw_ui_glyph(frame_9, *tpl_selector, sel_pt, white_ink, std::array<std::uint8_t, 3>{63, 69, 71});
        draw_level_glyph(frame_9, single_9, ten_pt, {215, 248, 254}, 0.78);
        CHECK(!vision.button(frame_9.view(), "ten").has_value());
    }

    // 4. prepare_camera 切层后淡入延迟：第 3 帧才出现 10 层，只滑 1 次切层 + 2 次俯视，不重复切层滑动
    {
        struct FakeClock final : public petit::IClock {
            double t = 0.0;
            double now_s() const override { return t; }
            void sleep_s(double s) override { t += std::max(0.0, s); }
        };
        struct RecTouch final : public petit::ITouchBackend {
            int clicks = 0;
            int swipes = 0;
            bool touch_down(int, int, int, int = 1) override { return true; }
            bool touch_move(int, int, int, int = 1) override { return true; }
            bool touch_up(int) override { return true; }
            bool click(int, int, int = 0, int = 1) override { ++clicks; return true; }
            bool swipe(int, int, int, int, int, int = 0, int = 1) override { ++swipes; return true; }
        };
        struct SeqFrames final : public petit::IFrameSource {
            explicit SeqFrames(std::vector<petit::Image> s) : seq(std::move(s)) {}
            std::vector<petit::Image> seq;
            std::size_t idx = 0;
            petit::Result<petit::Image> capture() override {
                const std::size_t i = std::min(idx, seq.size() - 1);
                ++idx;
                return petit::Result<petit::Image>::success(seq[i].clone());
            }
        };

        petit::Image f_initial(1280, 720, petit::PixelFormat::BGR24);
        f_initial.fill_bgr(195, 232, 245);
        draw_ui_glyph(f_initial, *tpl_selector, sel_pt, white_ink, std::array<std::uint8_t, 3>{63, 69, 71});
        draw_level_glyph(f_initial, *tpl_plant, plant_pt, white_ink, 1.0);

        petit::Image f_dropdown = f_initial.clone();
        f_dropdown.fill_rect_bgr(petit::Rect{1140, 121, 80, 20}, 95, 231, 255);

        petit::Image f_fading = f_initial.clone();
        petit::Image f_ten = bright_ten.clone();

        FakeClock clk;
        RecTouch touch;
        petit::TouchGuard guard(touch, petit::capability_for_backend(petit::BackendMode::Shizuku));
        petit::CoordMapper mapper(1280, 720);
        SeqFrames frames{{f_initial, f_dropdown, f_fading, f_fading, f_ten}};
        petit::TaskContext ctx{};
        ctx.frames = &frames;
        ctx.touch = &guard;
        ctx.clock = &clk;
        ctx.mapper = &mapper;
        ctx.resolver = &resolver;
        petit::flower_place_detail::FlowerPlacementRunner runner(ctx, {});
        CHECK(runner.load_vision_from_resolver(resolver));
        runner.prepare_camera_for_test();
        CHECK(touch.clicks == 1);
        CHECK(touch.swipes == 3); // 1 次切 10 层 + 2 次下拖俯视
    }
}

void test_raised_bottom_bar_vision_and_flow_pr1802() {
    const auto res_root = find_repo_resource_root();
    CHECK(!res_root.empty());
    if (res_root.empty()) return;

    const auto ui_dir = res_root / "data" / "flower_ui";
    const auto tpl_plant = petit::flower_detail::load_npy_gray8(ui_dir / "plant.npy");
    const auto tpl_flower = petit::flower_detail::load_npy_gray8(ui_dir / "flower.npy");
    const auto tpl_selector = petit::flower_detail::load_npy_gray8(ui_dir / "selector.npy");
    const auto tpl_brush = petit::flower_detail::load_npy_bgr24(ui_dir / "brush.npy");
    const auto tpl_moon = petit::flower_detail::load_npy_bgr24(ui_dir / "moon.npy");
    CHECK(tpl_plant && tpl_flower && tpl_selector && tpl_brush && tpl_moon);
    if (!tpl_plant || !tpl_flower || !tpl_selector || !tpl_brush || !tpl_moon) return;

    const petit::Image tpl_collapse = petit::FlowerVision::make_collapse_glyph();
    petit::ResourceResolver resolver(res_root, res_root.parent_path());
    petit::FlowerVision vision(1.0, 1.0);
    CHECK(vision.load_from_resolver(resolver));

    const std::array<std::uint8_t, 3> white_ink{217, 250, 255};
    const std::array<std::uint8_t, 3> dark_ink{50, 71, 90};
    const petit::Point sel_pt{1230, 131};
    const petit::Point raised_plant{797, 720 - 450};
    const petit::Point collapse_pt{1280 - 53, 720 - 450};
    const petit::Point normal_plant{797, 720 - 203};
    const petit::Point flower_pt{265, 720 - 142};

    auto draw_bgr_icon = [](petit::Image& frame, const petit::Image& icon, petit::Point top_left) {
        for (int y = 0; y < icon.height(); ++y) {
            for (int x = 0; x < icon.width(); ++x) {
                const std::uint8_t* p = icon.row(y) + x * 3;
                frame.set_bgr(top_left.x + x, top_left.y + y, p[0], p[1], p[2]);
            }
        }
    };

    // 1. 视觉识别：无 selector 拒绝；有 selector + 拉高 plant + 暗色药丸收起键 -> menu_stage=="raised" 且命中收起键
    petit::Image raised(1280, 720, petit::PixelFormat::BGR24);
    raised.fill_bgr(202, 218, 223);
    draw_ui_glyph(raised, *tpl_plant, raised_plant, white_ink);
    draw_filled_ellipse_bgr(raised, collapse_pt, 18, 18, 54, 60, 58);
    draw_ui_glyph(raised, tpl_collapse, collapse_pt, white_ink);
    CHECK(!vision.menu_stage(raised.view()).has_value());
    CHECK(!vision.collapse_button(raised.view()).has_value());

    draw_ui_glyph(raised, *tpl_selector, sel_pt, white_ink, std::array<std::uint8_t, 3>{63, 69, 71});
    CHECK(!vision.button(raised.view(), "plant").has_value());
    CHECK(vision.menu_stage(raised.view()) == std::optional<std::string>("raised"));
    const auto hit = vision.collapse_button(raised.view());
    CHECK(hit.has_value() && std::abs(hit->x - collapse_pt.x) <= 2 && std::abs(hit->y - collapse_pt.y) <= 2);
    CHECK(vision.collapse_button(scale_brightness_bgr(raised, 0.65, 90.0).view()).has_value());

    // 2. 缺少深色药丸衬底或上下翻转（展开图标）必须拒绝
    petit::Image no_pill(1280, 720, petit::PixelFormat::BGR24);
    no_pill.fill_bgr(202, 218, 223);
    draw_ui_glyph(no_pill, *tpl_selector, sel_pt, white_ink, std::array<std::uint8_t, 3>{63, 69, 71});
    draw_ui_glyph(no_pill, *tpl_plant, raised_plant, white_ink);
    draw_ui_glyph(no_pill, tpl_collapse, collapse_pt, white_ink);
    CHECK(!vision.collapse_button(no_pill.view()).has_value());

    petit::Image flipped_glyph(tpl_collapse.width(), tpl_collapse.height(), petit::PixelFormat::Gray8, 0);
    for (int y = 0; y < tpl_collapse.height(); ++y) {
        std::memcpy(flipped_glyph.row(y), tpl_collapse.row(tpl_collapse.height() - 1 - y), tpl_collapse.width());
    }
    petit::Image expand_only(1280, 720, petit::PixelFormat::BGR24);
    expand_only.fill_bgr(202, 218, 223);
    draw_ui_glyph(expand_only, *tpl_selector, sel_pt, white_ink, std::array<std::uint8_t, 3>{63, 69, 71});
    draw_ui_glyph(expand_only, *tpl_plant, raised_plant, white_ink);
    draw_filled_ellipse_bgr(expand_only, collapse_pt, 18, 18, 54, 60, 58);
    draw_ui_glyph(expand_only, flipped_glyph, collapse_pt, white_ink);
    CHECK(!vision.collapse_button(expand_only.view()).has_value());

    // 3. 正常单行底栏不得触发 collapse_button
    petit::Image normal_items(1280, 720, petit::PixelFormat::BGR24);
    normal_items.fill_bgr(202, 218, 223);
    draw_ui_glyph(normal_items, *tpl_selector, sel_pt, white_ink, std::array<std::uint8_t, 3>{63, 69, 71});
    draw_ui_glyph(normal_items, *tpl_plant, normal_plant, white_ink);
    draw_bgr_icon(normal_items, *tpl_brush, petit::Point{40, 20});
    CHECK(vision.menu_stage(normal_items.view()) == std::optional<std::string>("items"));
    CHECK(!vision.collapse_button(normal_items.view()).has_value());

    petit::Image f_flowers = normal_items.clone();
    f_flowers.fill_rect_bgr(petit::Rect{normal_plant.x - 18, normal_plant.y + 15, 36, 6}, 95, 231, 255);
    draw_filled_ellipse_bgr(f_flowers, flower_pt, 24, 24, 95, 231, 255);
    draw_ui_glyph(f_flowers, *tpl_flower, flower_pt, dark_ink);

    petit::Image f_moon(1280, 720, petit::PixelFormat::BGR24);
    f_moon.fill_bgr(202, 218, 223);
    draw_ui_glyph(f_moon, *tpl_selector, sel_pt, white_ink, std::array<std::uint8_t, 3>{63, 69, 71});
    draw_bgr_icon(f_moon, *tpl_moon, petit::Point{40, 20});

    // 4. 流程：从拉高底栏自动收起并直达 flowers，以及滞留拉高底栏 3 次重试失败抛出中文提示
    struct FakeClock final : public petit::IClock {
        double t = 0.0;
        double now_s() const override { return t; }
        void sleep_s(double s) override { t += std::max(0.0, s); }
    };
    struct RecTouch final : public petit::ITouchBackend {
        std::vector<petit::Point> clicks;
        bool touch_down(int, int, int, int = 1) override { return true; }
        bool touch_move(int, int, int, int = 1) override { return true; }
        bool touch_up(int) override { return true; }
        bool click(int x, int y, int = 0, int = 1) override { clicks.push_back({x, y}); return true; }
        bool swipe(int, int, int, int, int, int = 0, int = 1) override { return true; }
    };
    struct SeqFrames final : public petit::IFrameSource {
        explicit SeqFrames(std::vector<petit::Image> s) : seq(std::move(s)) {}
        std::vector<petit::Image> seq;
        std::size_t idx = 0;
        petit::Result<petit::Image> capture() override {
            const std::size_t i = std::min(idx, seq.size() - 1);
            ++idx;
            return petit::Result<petit::Image>::success(seq[i].clone());
        }
    };

    // 4a. 扫描入口从 raised 收起直达 flowers（仅点 1 次收起键）
    {
        FakeClock clk;
        RecTouch touch;
        petit::TouchGuard guard(touch, petit::capability_for_backend(petit::BackendMode::Shizuku));
        petit::CoordMapper mapper(1280, 720);
        SeqFrames frames{{raised, raised, f_flowers}};
        petit::TaskContext ctx{};
        ctx.frames = &frames;
        ctx.touch = &guard;
        ctx.clock = &clk;
        ctx.mapper = &mapper;
        ctx.resolver = &resolver;
        petit::flower_place_detail::FlowerPlacementRunner runner(ctx, {});
        CHECK(runner.load_vision_from_resolver(resolver));
        const auto out = runner.open_flowers_for_test(raised.clone(), false);
        CHECK(runner.vision_for_test().menu_stage(out.view()) == std::optional<std::string>("flowers"));
        CHECK(touch.clicks.size() == 1);
        if (!touch.clicks.empty()) {
            CHECK(std::abs(touch.clicks[0].x - collapse_pt.x) <= 2 &&
                  std::abs(touch.clicks[0].y - collapse_pt.y) <= 2);
        }
    }

    // 4b. 卡死在 raised 状态重试 3 次后报错
    {
        FakeClock clk;
        RecTouch touch;
        petit::TouchGuard guard(touch, petit::capability_for_backend(petit::BackendMode::Shizuku));
        petit::CoordMapper mapper(1280, 720);
        SeqFrames frames{{raised}};
        petit::TaskContext ctx{};
        ctx.frames = &frames;
        ctx.touch = &guard;
        ctx.clock = &clk;
        ctx.mapper = &mapper;
        ctx.resolver = &resolver;
        petit::flower_place_detail::FlowerPlacementRunner runner(ctx, {});
        CHECK(runner.load_vision_from_resolver(resolver));
        bool threw = false;
        try {
            (void)runner.open_flowers_for_test(raised.clone(), false);
        } catch (const petit::flower_place_detail::PlacementFailure& e) {
            const std::string msg = e.what();
            threw = (msg.find("拉高展开") != std::string::npos &&
                     msg.find("未能自动收起") != std::string::npos);
        }
        CHECK(threw);
        CHECK(touch.clicks.size() == 3);
    }

    // 4c. reset_heading=true 在入口处于 raised：先收起底栏再点画笔/月亮并直达 flowers
    {
        FakeClock clk;
        RecTouch touch;
        petit::TouchGuard guard(touch, petit::capability_for_backend(petit::BackendMode::Shizuku));
        petit::CoordMapper mapper(1280, 720);
        SeqFrames frames{{normal_items, normal_items, f_moon, f_flowers}};
        petit::TaskContext ctx{};
        ctx.frames = &frames;
        ctx.touch = &guard;
        ctx.clock = &clk;
        ctx.mapper = &mapper;
        ctx.resolver = &resolver;
        petit::flower_place_detail::FlowerPlacementRunner runner(ctx, {});
        CHECK(runner.load_vision_from_resolver(resolver));
        const auto out = runner.open_flowers_for_test(raised.clone(), true);
        CHECK(runner.vision_for_test().menu_stage(out.view()) == std::optional<std::string>("flowers"));
        CHECK(touch.clicks.size() == 3); // collapse + brush + moon
    }
}

void test_read_inventory_early_stop_pr1894() {
    auto mk = [](std::string name, bool bud, std::optional<int> count) {
        petit::FlowerStack st;
        st.name = std::move(name);
        st.bud = bud;
        st.count = count;
        return st;
    };

    // 1. 第 0 页已满足全部 required -> 立即早停（0 次翻页）
    {
        const std::map<std::string, int> req{{"白百合", 5}};
        petit::FlowerInventoryEarlyStopTracker tracker(&req);
        CHECK(tracker.observe_page({mk("白百合", false, 5), mk("黄百合", false, 2)}));
    }

    // 2. 第 0 页只够一种，第 1 页补齐第二种 -> 第 1 页停，无需翻到第 2 页
    {
        const std::map<std::string, int> req{{"白百合", 5}, {"黄百合", 3}};
        petit::FlowerInventoryEarlyStopTracker tracker(&req);
        CHECK(!tracker.observe_page({mk("白百合", false, 6)}));
        CHECK(tracker.observe_page({mk("黄百合", true, 3)}));
    }

    // 3. 全量扫描（required == nullptr）永远不早停
    {
        petit::FlowerInventoryEarlyStopTracker tracker(nullptr);
        CHECK(!tracker.observe_page({mk("白百合", false, 99)}));
        CHECK(!tracker.observe_page({mk("黄百合", false, 99)}));
    }

    // 4. 第 0 页存在同花色未读清花株（即使花苞已够 5 株），必须继续翻页直至该堆叠读清
    {
        const std::map<std::string, int> req{{"白百合", 5}};
        petit::FlowerInventoryEarlyStopTracker tracker(&req);
        const std::vector<petit::FlowerStack> p0 = {
            mk("白百合", true, 5),
            mk("白百合", false, std::nullopt),
        };
        const std::vector<petit::FlowerStack> p1 = {
            mk("白百合", false, 2),
        };
        CHECK(!tracker.observe_page(p0));
        CHECK(tracker.observe_page(p1));
        std::vector<petit::FlowerStack> all = p0;
        all.insert(all.end(), p1.begin(), p1.end());
        const auto res = petit::flower_inventory_counts(all, &req);
        CHECK(res.ok() && res.value.at("白百合") == 7);
    }
}

} // namespace

int main() {
    test_load_real_flower_resources();
    test_grid_near_and_camera_moved();
    test_preview_center_and_drop_visible();
    test_card_boxes_and_progress_bar();
    test_inventory_counts_and_targets();
    test_geometry_and_layout();
    test_checkpoint_resume_and_guardrails();
    test_snow_menu_contrast_and_yellow_dark_flower_pr1508();
    test_slow_tab_transitions_and_fresh_retry_coordinates_pr1508();
    test_flower_vision_legacy_parity_without_recognizer();
    test_flower_vision_neural_fast_path_parity_and_fallback();
    test_flower_placement_runner_neural_wiring();
    test_real_flower_dock_bank_smoke_if_present();
    test_bright_yellow_green_grass_preview_pr1788();
    test_level_ten_bright_bg_and_confirm_retries_pr1793();
    test_raised_bottom_bar_vision_and_flow_pr1802();
    test_read_inventory_early_stop_pr1894();
    if (g_failed == 0) {
        std::cout << "[PASS] test_flower_placement\n";
        return 0;
    }
    std::cerr << "[FAIL] test_flower_placement: " << g_failed << " failures\n";
    return 1;
}
