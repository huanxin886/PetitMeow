#include <algorithm>
#include <cmath>
#include <cstdint>
#include <cstdio>
#include <cstdlib>
#include <filesystem>
#include <fstream>
#include <iostream>
#include <map>
#include <string>
#include <vector>

#include "petit/flower_placement.hpp"
#include "petit/flower_vision.hpp"
#include "petit/image.hpp"
#include "petit/json_lite.hpp"
#include "petit/resource_resolver.hpp"
#include "petit/tasks.hpp"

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

    std::filesystem::remove_all(tmp_dir, ec);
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
    if (g_failed == 0) {
        std::cout << "[PASS] test_flower_placement\n";
        return 0;
    }
    std::cerr << "[FAIL] test_flower_placement: " << g_failed << " failures\n";
    return 1;
}
