#pragma once

#include <algorithm>
#include <cmath>
#include <cstdint>
#include <functional>
#include <optional>
#include <string>
#include <vector>

#include "petit/coord_mapper.hpp"
#include "petit/fishing_tuning_profile.hpp"
#include "petit/image.hpp"
#include "petit/tasks.hpp"
#include "petit/tasks_v2.hpp"

namespace petit::detail {
using BobberDetectHookFn =
    std::function<BobberHit(const ImageView&, const CoordMapper&, std::optional<Point>, const ReticleClassifierAI*)>;
void set_bobber_detect_test_hook(BobberDetectHookFn hook);
} // namespace petit::detail

namespace petit::aim_test_support {

struct TouchEvent {
    double ts = 0.0;
    std::string op;
    int contact = 0;
    int x = 0;
    int y = 0;
};

class FakeClock final : public IClock {
public:
    double t = 100.0;
    double now_s() const override { return t; }
    void sleep_s(double s) override {
        if (s > 0.0) {
            t += s;
        }
    }
};

class RecordingTouch final : public ITouchBackend {
public:
    FakeClock* clock = nullptr;
    std::vector<TouchEvent> events;

    bool click(int x, int y, int contact = 0, int = 1) override {
        events.push_back({clock ? clock->now_s() : 0.0, "click", contact, x, y});
        return true;
    }
    bool touch_down(int contact, int x, int y, int = 1) override {
        events.push_back({clock ? clock->now_s() : 0.0, "down", contact, x, y});
        return true;
    }
    bool touch_move(int contact, int x, int y, int = 1) override {
        events.push_back({clock ? clock->now_s() : 0.0, "move", contact, x, y});
        return true;
    }
    bool touch_up(int contact) override {
        events.push_back({clock ? clock->now_s() : 0.0, "up", contact, 0, 0});
        return true;
    }
    bool swipe(int, int, int, int, int, int = 0, int = 1) override { return true; }
};

class LambdaFrames final : public IFrameSource {
public:
    explicit LambdaFrames(std::function<Image(int)> fn) : fn_(std::move(fn)) {}
    Result<Image> capture() override { return Result<Image>::success(fn_(++idx_)); }

private:
    std::function<Image(int)> fn_;
    int idx_ = 0;
};

class LambdaHudProbe final : public IHudProbe {
public:
    explicit LambdaHudProbe(std::function<bool()> fn) : fn_(std::move(fn)) {}
    bool is_idle_hud(const ImageView&, const CoordMapper&) override { return fn_(); }
    bool is_rod_equipped(const ImageView&, const CoordMapper&) override { return true; }

private:
    std::function<bool()> fn_;
};

struct BobberHookResetGuard {
    ~BobberHookResetGuard() { petit::detail::set_bobber_detect_test_hook({}); }
};

inline void draw_filled_circle(Image& img, int cx, int cy, int r, std::uint8_t b, std::uint8_t g, std::uint8_t rr) {
    const int y0 = std::max(0, cy - r);
    const int y1 = std::min(img.height() - 1, cy + r);
    const int x0 = std::max(0, cx - r);
    const int x1 = std::min(img.width() - 1, cx + r);
    for (int y = y0; y <= y1; ++y) {
        std::uint8_t* row = img.row(y);
        for (int x = x0; x <= x1; ++x) {
            const int dx = x - cx;
            const int dy = y - cy;
            if (dx * dx + dy * dy <= r * r) {
                row[x * 3 + 0] = b;
                row[x * 3 + 1] = g;
                row[x * 3 + 2] = rr;
            }
        }
    }
}

inline void draw_yellow_ripple_button(Image& img) {
    const int cx = 1135;
    const int cy = 545;
    for (int y = 445; y < 645; ++y) {
        std::uint8_t* row = img.row(y);
        for (int x = 1035; x < 1235; ++x) {
            const double d = std::hypot(static_cast<double>(x - cx), static_cast<double>(y - cy));
            if ((d >= 46.0 && d <= 56.0) || (d >= 72.0 && d <= 80.0)) {
                row[x * 3 + 0] = 35;
                row[x * 3 + 1] = 225;
                row[x * 3 + 2] = 250;
            }
        }
    }
}

inline Image make_minimal_miss_tpl() {
    Image tpl(24, 30, 3);
    tpl.fill_bgr(120, 80, 20);
    tpl.fill_rect_bgr({8, 6, 8, 18}, 245, 245, 245);
    return tpl;
}

inline BobberHit make_solid_ai_bobber(Point center, double conf) {
    BobberHit bh{};
    bh.state = BobberState::Hit;
    bh.center = center;
    bh.scale = 1.0;
    bh.ring_cov = 0.85;
    bh.ring_transitions = 2;
    bh.ai_used = true;
    bh.ai_label = ReticleClass::Solid;
    bh.ai_confidence = conf;
    bh.ai_probs = {0.01, std::max(0.0, 0.98 - conf), conf, 0.01};
    return bh;
}

inline BobberHit make_miss_ai_bobber(Point center) {
    BobberHit bh{};
    bh.state = BobberState::Miss;
    bh.center = center;
    bh.scale = 1.0;
    bh.ai_used = true;
    bh.ai_label = ReticleClass::Miss;
    bh.ai_confidence = 0.92;
    bh.ai_probs = {0.02, 0.92, 0.03, 0.03};
    return bh;
}

} // namespace petit::aim_test_support
