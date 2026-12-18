#include "petit/radiant_screenshot.hpp"

#include <algorithm>
#include <array>
#include <atomic>
#include <cctype>
#include <chrono>
#include <cmath>
#include <cstdlib>
#include <ctime>
#include <iomanip>
#include <sstream>

#include "petit/nav/island_cache.hpp"
#include "petit/tasks.hpp"
#include "task_internal.hpp"

namespace petit {

namespace {

namespace fs = std::filesystem;

std::string trim_ascii(std::string_view sv) {
    std::size_t b = 0;
    std::size_t e = sv.size();
    while (b < e && std::isspace(static_cast<unsigned char>(sv[b])) != 0) ++b;
    while (e > b && std::isspace(static_cast<unsigned char>(sv[e - 1])) != 0) --e;
    return std::string(sv.substr(b, e - b));
}

std::string to_lower_ascii(std::string_view sv) {
    std::string out;
    out.reserve(sv.size());
    for (unsigned char c : sv) {
        out.push_back(static_cast<char>(std::tolower(c)));
    }
    return out;
}

std::string sanitize_mode_tag(std::string_view raw) {
    std::string out;
    out.reserve(std::min<std::size_t>(24, raw.size()));
    for (unsigned char c : raw) {
        if (std::isalnum(c) != 0 || c == '_' || c == '-') {
            out.push_back(static_cast<char>(std::tolower(c)));
            if (out.size() >= 24) break;
        }
    }
    return out.empty() ? std::string("catch") : out;
}

bool is_disallowed_system_prefix(const std::string& norm_lower) {
    static constexpr std::array<std::string_view, 14> kBlockedPrefixes = {
        "/system", "/vendor", "/product", "/apex", "/proc", "/sys",
        "/dev", "/etc", "/bin", "/sbin", "/root", "/boot",
        "c:/windows", "c:/program files",
    };
    if (norm_lower == "/" || norm_lower == "c:" || norm_lower == "c:/") {
        return true;
    }
    for (std::string_view pref : kBlockedPrefixes) {
        if (norm_lower == pref) return true;
        if (norm_lower.size() > pref.size() &&
            norm_lower.compare(0, pref.size(), pref) == 0 &&
            norm_lower[pref.size()] == '/') {
            return true;
        }
    }
    return false;
}

fs::path resolve_writable_base(const TaskContext& ctx) {
    if (!ctx.debug_root.empty()) {
        return ctx.debug_root;
    }
    if (const char* env_p = std::getenv("PETIT_PI_ROOT"); env_p != nullptr && env_p[0] != '\0') {
        return fs::path(env_p);
    }
    if (ctx.resolver != nullptr) {
        if (!ctx.resolver->overrides_root().empty()) {
            const fs::path ov = ctx.resolver->overrides_root();
            return ov.has_parent_path() ? ov.parent_path() : ov;
        }
        if (!ctx.resolver->resource_root().empty()) {
            const fs::path rr = ctx.resolver->resource_root();
            return rr.has_parent_path() ? rr.parent_path() : rr;
        }
    }
    std::error_code ec;
    const fs::path cwd = fs::current_path(ec);
    return ec ? fs::path(".") : cwd;
}

std::string format_timestamp_ms() {
    using namespace std::chrono;
    const auto now = system_clock::now();
    const auto ms_total = duration_cast<milliseconds>(now.time_since_epoch()).count();
    const int ms_part = static_cast<int>((ms_total % 1000 + 1000) % 1000);
    const std::time_t tt = system_clock::to_time_t(now);
    std::tm tm_local{};
#if defined(_WIN32)
    localtime_s(&tm_local, &tt);
#else
    localtime_r(&tt, &tm_local);
#endif
    std::ostringstream oss;
    oss << std::setfill('0')
        << std::setw(4) << (tm_local.tm_year + 1900)
        << std::setw(2) << (tm_local.tm_mon + 1)
        << std::setw(2) << tm_local.tm_mday
        << '-'
        << std::setw(2) << tm_local.tm_hour
        << std::setw(2) << tm_local.tm_min
        << std::setw(2) << tm_local.tm_sec
        << '-'
        << std::setw(3) << ms_part;
    return oss.str();
}

} // namespace

bool is_safe_radiant_screenshot_dir_spec(std::string_view raw_dir) {
    const std::string trimmed = trim_ascii(raw_dir);
    if (trimmed.empty()) {
        return true;
    }
    if (trimmed.size() > 240) {
        return false;
    }
    // 拒绝 UNC 网络路径与控制字符、通配符等非法路径字符
    if (trimmed.size() >= 2 &&
        ((trimmed[0] == '\\' && trimmed[1] == '\\') || (trimmed[0] == '/' && trimmed[1] == '/'))) {
        return false;
    }
    for (std::size_t i = 0; i < trimmed.size(); ++i) {
        const unsigned char c = static_cast<unsigned char>(trimmed[i]);
        if (c < 0x20 || c == 0x7F) return false;
        if (c == '*' || c == '?' || c == '"' || c == '<' || c == '>' || c == '|') return false;
        // 仅允许 Windows 盘符首位置 `X:` 冒号，其余位置禁止冒号
        if (c == ':' && !(i == 1 && std::isalpha(static_cast<unsigned char>(trimmed[0])) != 0)) {
            return false;
        }
    }

    // 逐分段检查路径遍历，避免任何 `..` 逃逸目录
    std::string slash_norm = trimmed;
    std::replace(slash_norm.begin(), slash_norm.end(), '\\', '/');
    std::size_t pos = 0;
    while (pos <= slash_norm.size()) {
        const std::size_t next = slash_norm.find('/', pos);
        const std::size_t end = (next == std::string::npos) ? slash_norm.size() : next;
        const std::string_view seg(slash_norm.data() + pos, end - pos);
        if (seg == "..") {
            return false;
        }
        if (next == std::string::npos) break;
        pos = next + 1;
    }

    // 规范化尾斜杠后拦截系统敏感绝对目录
    std::string lower = to_lower_ascii(slash_norm);
    while (lower.size() > 1 && lower.back() == '/') {
        lower.pop_back();
    }
    if (is_disallowed_system_prefix(lower)) {
        return false;
    }
    return true;
}

Result<fs::path> resolve_radiant_screenshot_dir(const TaskContext& ctx, std::string_view configured_dir) {
    if (!is_safe_radiant_screenshot_dir_spec(configured_dir)) {
        return Result<fs::path>::failure("截图保存目录包含非法字符、路径遍历或受限系统路径");
    }
    const std::string trimmed = trim_ascii(configured_dir);
    const fs::path base = resolve_writable_base(ctx);
    if (trimmed.empty()) {
        return Result<fs::path>::success((base / "overrides" / "fishing_screenshots").lexically_normal());
    }
    const fs::path candidate(trimmed);
    if (candidate.is_absolute()) {
        return Result<fs::path>::success(candidate.lexically_normal());
    }
    const fs::path combined = (base / candidate).lexically_normal();
    const fs::path rel_check = combined.lexically_relative(base.lexically_normal());
    if (rel_check.empty()) {
        return Result<fs::path>::failure("截图相对目录无法解析到安全基准目录内");
    }
    for (const auto& part : rel_check) {
        if (part == "..") {
            return Result<fs::path>::failure("截图相对目录越出安全基准目录");
        }
    }
    return Result<fs::path>::success(combined);
}

void mask_bottom_right_uid(Image& img) {
    if (img.empty() || img.channels() < 3) {
        return;
    }
    const int w = img.width();
    const int h = img.height();
    const int ch = img.channels();
    // 同步 App UidMasker (1010..1280, 675..720 @ 1280x720)，同时完整覆盖上游 [1140,700,140,20] 区域。
    const int left = std::clamp(static_cast<int>(std::floor(static_cast<double>(w) * (1010.0 / 1280.0))), 0, w);
    const int top = std::clamp(static_cast<int>(std::floor(static_cast<double>(h) * (675.0 / 720.0))), 0, h);
    for (int y = top; y < h; ++y) {
        std::uint8_t* row = img.row(y);
        for (int x = left; x < w; ++x) {
            std::uint8_t* p = row + static_cast<std::size_t>(x) * static_cast<std::size_t>(ch);
            p[0] = 0;
            p[1] = 0;
            p[2] = 0;
            if (ch >= 4) {
                p[3] = 255;
            }
        }
    }
}

RadiantScreenshotSaveResult save_radiant_catch_screenshot(TaskContext& ctx,
                                                          const RadiantScreenshotConfig& cfg,
                                                          const ImageView& primary_frame,
                                                          const ImageView& fallback_frame,
                                                          std::string_view fish_name,
                                                          std::string_view mode_tag) {
    RadiantScreenshotSaveResult out{};
    if (!cfg.enabled) {
        return out;
    }
    out.attempted = true;

    const auto dir_res = resolve_radiant_screenshot_dir(ctx, cfg.dir);
    if (!dir_res.ok()) {
        out.error = dir_res.error;
        detail::emit_warn(ctx, "焕彩截图目录无效，本次跳过保存：" + dir_res.error);
        return out;
    }

    Image owned_live;
    ImageView src = !primary_frame.empty() ? primary_frame : fallback_frame;
    if (src.empty() && ctx.frames != nullptr && !ctx.should_stop()) {
        if (auto cap = ctx.frames->capture(); cap.ok() && !cap.value.empty()) {
            owned_live = std::move(cap.value);
            src = owned_live.view();
        }
    }
    if (src.empty() || src.channels() < 3) {
        out.error = "无可用焕彩鱼获画面帧";
        detail::emit_warn(ctx, "焕彩截图保存跳过：" + out.error);
        return out;
    }

    Image shot = Image::from_view(src);
    if (cfg.mask_uid) {
        mask_bottom_right_uid(shot);
    }

    std::error_code ec;
    fs::create_directories(dir_res.value, ec);
    if (ec) {
        out.error = "创建截图目录失败: " + ec.message();
        detail::emit_warn(ctx, "焕彩截图保存失败，继续钓鱼：" + out.error);
        return out;
    }

    static std::atomic<std::uint64_t> g_shot_seq{0};
    const std::uint64_t seq = g_shot_seq.fetch_add(1, std::memory_order_relaxed) + 1;
    const std::string stamp = format_timestamp_ms();
    const std::string mode = sanitize_mode_tag(mode_tag);

    fs::path target_path;
    for (int attempt = 0; attempt < 32; ++attempt) {
        std::ostringstream fname;
        fname << "radiant_" << mode << '_' << stamp << '_' << seq;
        if (attempt > 0) {
            fname << '_' << attempt;
        }
        fname << ".png";
        fs::path cand = dir_res.value / fname.str();
        std::error_code ex_ec;
        if (!fs::exists(cand, ex_ec)) {
            target_path = std::move(cand);
            break;
        }
    }
    if (target_path.empty()) {
        out.error = "无法分配防覆盖截图文件名";
        detail::emit_warn(ctx, "焕彩截图保存失败，继续钓鱼：" + out.error);
        return out;
    }

    const auto saved = nav::save_png_file(target_path, shot.view());
    if (!saved.ok()) {
        out.error = saved.error;
        detail::emit_warn(ctx, "焕彩截图保存失败，继续钓鱼：" + saved.error);
        return out;
    }

    out.saved = true;
    out.path = target_path;
    std::string gallery_path = target_path.string();
    gallery_path.erase(
        std::remove_if(gallery_path.begin(), gallery_path.end(),
                       [](char c) { return c == '\r' || c == '\n'; }),
        gallery_path.end());
    ctx.emit_log("@@PETIT:GALLERY@@ " + gallery_path);
    const std::string name_note = fish_name.empty() ? std::string() : ("（" + std::string(fish_name) + "）");
    const std::string kind_label = (mode == "miracle_feast") ? "奇迹的盛宴截图" : "焕彩鱼获截图";
    detail::emit_info(ctx, "已保存" + kind_label + name_note + "：" + target_path.filename().string());
    return out;
}

} // namespace petit
