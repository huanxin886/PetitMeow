#include "petit/blueprint/task_blueprint_build.hpp"

#include <algorithm>
#include <array>
#include <cctype>
#include <cmath>
#include <cstdlib>
#include <deque>
#include <fstream>
#include <limits>
#include <map>
#include <set>
#include <sstream>
#include <system_error>
#include <utility>

#include "petit/common/json/json_extract.hpp"
#include "petit/common/runtime/log.hpp"
#include "petit/common/runtime/op_tracer.hpp"
#include "petit/common/runtime/runtime_env.hpp"
#include "petit/common/runtime/telemetry.hpp"
#include "petit/common/text/ascii_str.hpp"
#include "petit/common/text/number_parse.hpp"
#include "petit/json_lite.hpp"
#include "blueprint_internal.hpp"

namespace petit::blueprint {

namespace {

namespace fs = std::filesystem;

constexpr std::size_t kMaxBlueprintJsonBytes = 4u * 1024u * 1024u;
constexpr std::size_t kMaxTotalBlueprintCells = 50000u;
constexpr std::size_t kMaxPackIdLength = 64u;

struct WorldCellLess {
    bool operator()(const WorldCell& a, const WorldCell& b) const noexcept {
        return (a.gz < b.gz) || (a.gz == b.gz && a.gx < b.gx);
    }
};

using ::petit::common::to_lower_ascii;
using ::petit::common::trim_ascii;

bool is_ascii_alnum(char c) noexcept {
    const auto u = static_cast<unsigned char>(c);
    return (u >= '0' && u <= '9') || (u >= 'A' && u <= 'Z') || (u >= 'a' && u <= 'z');
}

// 与 BlueprintPackStore.UID_PATTERN 同构：检测裸玩家 UID 模式，拒绝写入/读取含裸 UID 的标识。
bool contains_raw_uid_pattern(std::string_view s) noexcept {
    for (std::size_t i = 0; i + 9 <= s.size(); ++i) {
        if (i > 0 && is_ascii_alnum(s[i - 1])) {
            continue;
        }
        if (!petit::common::ieq_ascii(s.substr(i, 3), "uid")) {
            continue;
        }
        std::size_t pos = i + 3;
        if (pos < s.size() && (s[pos] == '_' || s[pos] == '-')) {
            ++pos;
        }
        std::size_t digits = 0;
        while (pos < s.size() && s[pos] >= '0' && s[pos] <= '9') {
            ++digits;
            ++pos;
        }
        if (digits >= 6u) {
            return true;
        }
    }
    return false;
}

const JsonValue* find_any(const JsonValue& obj, std::string_view k1, std::string_view k2 = {}) {
    if (!obj.is_object()) return nullptr;
    if (const auto* v = obj.find(k1); v != nullptr) return v;
    if (!k2.empty()) {
        if (const auto* v = obj.find(k2); v != nullptr) return v;
    }
    return nullptr;
}

std::string get_string_any(const JsonValue& obj,
                           std::string_view k1,
                           std::string_view k2 = {},
                           std::string_view fallback = {}) {
    if (!obj.is_object()) return std::string(fallback);
    return k2.empty() ? petit::common::json_string(obj, k1, fallback)
                      : petit::common::json_string_any(obj, {k1, k2}, fallback);
}

std::optional<int> get_opt_int_any(const JsonValue& obj, std::string_view k1, std::string_view k2 = {}) {
    const auto* v = find_any(obj, k1, k2);
    if (v == nullptr || !v->is_number()) return std::nullopt;
    const double d = v->as_double();
    if (!std::isfinite(d) ||
        d < static_cast<double>(std::numeric_limits<int>::min()) ||
        d > static_cast<double>(std::numeric_limits<int>::max())) {
        return std::nullopt;
    }
    return v->as_int();
}

// 32 位有符号整数防溢出加法：在 int64_t 域完成求合并校验范围，消除有符号整数溢出 UB。
[[nodiscard]] bool checked_add_i32(int a, int b, int& out) noexcept {
    const std::int64_t sum = static_cast<std::int64_t>(a) + static_cast<std::int64_t>(b);
    if (sum < static_cast<std::int64_t>(std::numeric_limits<int>::min()) ||
        sum > static_cast<std::int64_t>(std::numeric_limits<int>::max())) {
        return false;
    }
    out = static_cast<int>(sum);
    return true;
}

std::optional<std::int64_t> get_opt_int64_any(const JsonValue& obj,
                                              std::string_view k1,
                                              std::string_view k2 = {}) {
    const auto* v = find_any(obj, k1, k2);
    if (v == nullptr || !v->is_number()) return std::nullopt;
    const double d = v->as_double();
    if (!std::isfinite(d)) return std::nullopt;
    return v->as_int64();
}

std::optional<bool> get_opt_bool_any(const JsonValue& obj, std::string_view k1, std::string_view k2 = {}) {
    const auto* v = find_any(obj, k1, k2);
    if (v == nullptr || !v->is_bool()) return std::nullopt;
    return v->as_bool();
}

bool is_safe_relative_subpath(std::string_view rel) noexcept {
    if (rel.empty()) return false;
    const fs::path p(rel);
    if (p.is_absolute() || p.has_root_name() || p.has_root_directory()) return false;
    for (const auto& part : p) {
        if (part == "..") return false;
    }
    return true;
}

Result<std::string> read_text_file_bounded(const fs::path& path, std::size_t max_bytes) {
    std::error_code ec;
    if (!fs::is_regular_file(path, ec) || ec) {
        return Result<std::string>::failure("文件不存在或不可读: " + path.generic_string());
    }
    const auto sz = fs::file_size(path, ec);
    if (ec) {
        return Result<std::string>::failure("无法获取文件大小: " + path.generic_string());
    }
    if (sz > max_bytes) {
        return Result<std::string>::failure("文件超过最大体积限制（4MB）: " + path.generic_string());
    }
    std::ifstream ifs(path, std::ios::binary);
    if (!ifs.is_open()) {
        return Result<std::string>::failure("无法打开文件: " + path.generic_string());
    }
    std::string content(static_cast<std::size_t>(sz), '\0');
    if (sz > 0 && !ifs.read(content.data(), static_cast<std::streamsize>(sz))) {
        return Result<std::string>::failure("读取文件中断: " + path.generic_string());
    }
    // 剥离外部导入文件可能携带的 UTF-8 BOM，避免合法 JSON 误报语法错。
    if (content.size() >= 3u &&
        static_cast<unsigned char>(content[0]) == 0xEFu &&
        static_cast<unsigned char>(content[1]) == 0xBBu &&
        static_cast<unsigned char>(content[2]) == 0xBFu) {
        content.erase(0, 3);
    }
    return Result<std::string>::success(std::move(content));
}

fs::path resolve_overrides_dir(const BlueprintBuildContext& ctx, const BlueprintBuildConfig& cfg) {
    if (!cfg.overrides_dir.empty()) return cfg.overrides_dir;
    if (!ctx.overrides_dir.empty()) return ctx.overrides_dir;
    if (const auto env_ov = ::petit::common::get_runtime_env("PETIT_OVERRIDES_DIR");
        env_ov.has_value() && !env_ov->empty()) {
        return fs::path(*env_ov);
    }
    if (const auto env_pi = ::petit::common::get_runtime_env("PI_USER_DATA_DIR");
        env_pi.has_value() && !env_pi->empty()) {
        return fs::path(*env_pi) / "overrides";
    }
    if (const auto env_root = ::petit::common::get_runtime_env("PETIT_PI_ROOT");
        env_root.has_value() && !env_root->empty()) {
        return fs::path(*env_root) / "overrides";
    }
    std::error_code ec;
    const fs::path cwd = fs::current_path(ec);
    if (!ec && fs::is_directory(cwd / "overrides", ec)) {
        return cwd / "overrides";
    }
    return {};
}

// --------------------------- 磁盘索引与蓝图文档模型 ---------------------------

struct PackMetaRecord {
    std::string pack_id;
    std::string name;
    std::string source; // "USER_UPLOAD" | "AI_MCP"
    std::string island_type;
    std::string blueprint_id;
    int revision = 0;
    std::string coordinate_version;
    std::int64_t updated_at_ms = 0;
};

struct PackIndexRecord {
    int schema_version = 1;
    std::string active_pack_id;
    std::vector<PackMetaRecord> packs;
};

std::string normalize_pack_source_tag(std::string_view raw) {
    const std::string low = to_lower_ascii(trim_ascii(raw));
    if (low == "user_upload") return "USER_UPLOAD";
    if (low == "ai_mcp") return "AI_MCP";
    return trim_ascii(raw);
}

bool pack_source_matches_filter(std::string_view pack_source, BlueprintSourceFilter filter) noexcept {
    if (filter == BlueprintSourceFilter::ActivePack) return true;
    const std::string norm = normalize_pack_source_tag(pack_source);
    if (filter == BlueprintSourceFilter::UserUpload) return norm == "USER_UPLOAD";
    if (filter == BlueprintSourceFilter::AiMcp) return norm == "AI_MCP";
    return false;
}

struct GridRectDoc {
    int gx = 0;
    int gz = 0;
    int width = 0;
    int height = 0;

    bool has_positive_size() const noexcept { return width > 0 && height > 0; }
    bool contains(WorldCell c) const noexcept {
        if (!has_positive_size()) return false;
        // 统一提升至 int64_t 比较，防止极值矩形 gx + width / gz + height 32 位有符号溢出绕过 KEEP 保护。
        const std::int64_t cx = static_cast<std::int64_t>(c.gx);
        const std::int64_t cz = static_cast<std::int64_t>(c.gz);
        const std::int64_t x0 = static_cast<std::int64_t>(gx);
        const std::int64_t z0 = static_cast<std::int64_t>(gz);
        return cx >= x0 && cx < (x0 + static_cast<std::int64_t>(width)) &&
               cz >= z0 && cz < (z0 + static_cast<std::int64_t>(height));
    }
};

// 精确计算 2D 轴对齐矩形并集覆盖格数：坐标压缩 + 扫描线区间合并，时间 O(K^2 log K)、空间 O(K)，
// 彻底取代逐格插入 std::set<WorldCell> 的 O(W*H) 分配，杜绝大尺寸 KEEP 保护区 OOM。
std::uint64_t compute_rect_union_area(const std::vector<GridRectDoc>& rects) {
    if (rects.empty()) return 0u;
    std::vector<std::int64_t> xs;
    xs.reserve(rects.size() * 2u);
    for (const auto& r : rects) {
        if (!r.has_positive_size()) continue;
        const std::int64_t x0 = static_cast<std::int64_t>(r.gx);
        const std::int64_t x1 = x0 + static_cast<std::int64_t>(r.width);
        xs.push_back(x0);
        xs.push_back(x1);
    }
    if (xs.size() < 2u) return 0u;
    std::sort(xs.begin(), xs.end());
    xs.erase(std::unique(xs.begin(), xs.end()), xs.end());

    std::uint64_t total_area = 0u;
    std::vector<std::pair<std::int64_t, std::int64_t>> z_intervals;
    z_intervals.reserve(rects.size());
    constexpr std::uint64_t kMaxU64 = std::numeric_limits<std::uint64_t>::max();

    for (std::size_t i = 0; i + 1u < xs.size(); ++i) {
        const std::int64_t strip_x0 = xs[i];
        const std::int64_t strip_x1 = xs[i + 1u];
        if (strip_x1 <= strip_x0) continue;
        const std::uint64_t strip_w = static_cast<std::uint64_t>(strip_x1 - strip_x0);

        z_intervals.clear();
        for (const auto& r : rects) {
            if (!r.has_positive_size()) continue;
            const std::int64_t rx0 = static_cast<std::int64_t>(r.gx);
            const std::int64_t rx1 = rx0 + static_cast<std::int64_t>(r.width);
            if (rx0 <= strip_x0 && rx1 >= strip_x1) {
                const std::int64_t rz0 = static_cast<std::int64_t>(r.gz);
                const std::int64_t rz1 = rz0 + static_cast<std::int64_t>(r.height);
                z_intervals.emplace_back(rz0, rz1);
            }
        }
        if (z_intervals.empty()) continue;

        std::sort(z_intervals.begin(), z_intervals.end());
        std::uint64_t covered_z = 0u;
        std::int64_t cur_z0 = z_intervals[0].first;
        std::int64_t cur_z1 = z_intervals[0].second;
        for (std::size_t j = 1u; j < z_intervals.size(); ++j) {
            if (z_intervals[j].first <= cur_z1) {
                if (z_intervals[j].second > cur_z1) {
                    cur_z1 = z_intervals[j].second;
                }
            } else {
                covered_z += static_cast<std::uint64_t>(cur_z1 - cur_z0);
                cur_z0 = z_intervals[j].first;
                cur_z1 = z_intervals[j].second;
            }
        }
        covered_z += static_cast<std::uint64_t>(cur_z1 - cur_z0);

        if (covered_z > 0u) {
            const std::uint64_t strip_area =
                (strip_w > kMaxU64 / covered_z) ? kMaxU64 : (strip_w * covered_z);
            total_area = (total_area > kMaxU64 - strip_area) ? kMaxU64 : (total_area + strip_area);
        }
    }
    return total_area;
}

struct TargetSetDoc {
    std::optional<int> build_level;
    std::optional<bool> water_present;
    std::optional<std::string> terrain_tag;
    std::optional<std::string> catalog_id;
    std::optional<int> rotation_deg;
    std::optional<std::string> material_id;
    std::optional<std::string> color_id;
    std::optional<std::string> stamp_id;
    std::optional<int> brush_size;
    std::map<std::string, std::string> extra_attributes;

    bool has_declared_property() const noexcept {
        return build_level.has_value() || water_present.has_value() || terrain_tag.has_value() ||
               catalog_id.has_value() || rotation_deg.has_value() || material_id.has_value() ||
               color_id.has_value() || stamp_id.has_value() || brush_size.has_value() ||
               !extra_attributes.empty();
    }

    bool conflicts_with(const TargetSetDoc& other) const noexcept {
        if (build_level && other.build_level && *build_level != *other.build_level) return true;
        if (water_present && other.water_present && *water_present != *other.water_present) return true;
        if (terrain_tag && other.terrain_tag && *terrain_tag != *other.terrain_tag) return true;
        if (catalog_id && other.catalog_id && *catalog_id != *other.catalog_id) return true;
        if (rotation_deg && other.rotation_deg && *rotation_deg != *other.rotation_deg) return true;
        if (material_id && other.material_id && *material_id != *other.material_id) return true;
        if (color_id && other.color_id && *color_id != *other.color_id) return true;
        if (stamp_id && other.stamp_id && *stamp_id != *other.stamp_id) return true;
        if (brush_size && other.brush_size && *brush_size != *other.brush_size) return true;
        for (const auto& [k, v] : extra_attributes) {
            if (const auto it = other.extra_attributes.find(k);
                it != other.extra_attributes.end() && it->second != v) {
                return true;
            }
        }
        return false;
    }

    void merge_from(const TargetSetDoc& other) {
        if (!build_level && other.build_level) build_level = other.build_level;
        if (!water_present && other.water_present) water_present = other.water_present;
        if (!terrain_tag && other.terrain_tag) terrain_tag = other.terrain_tag;
        if (!catalog_id && other.catalog_id) catalog_id = other.catalog_id;
        if (!rotation_deg && other.rotation_deg) rotation_deg = other.rotation_deg;
        if (!material_id && other.material_id) material_id = other.material_id;
        if (!color_id && other.color_id) color_id = other.color_id;
        if (!stamp_id && other.stamp_id) stamp_id = other.stamp_id;
        if (!brush_size && other.brush_size) brush_size = other.brush_size;
        for (const auto& [k, v] : other.extra_attributes) {
            extra_attributes.emplace(k, v);
        }
    }
};

struct TargetDoc {
    std::string id;
    std::string kind; // "terrain" | "object"
    int gx = 0;
    int gz = 0;
    int width = 0;
    int height = 0;
    TargetSetDoc set;
    std::vector<std::string> depends_on;
    int pivot_offset_gx = 0;
    int pivot_offset_gz = 0;
    std::vector<WorldCell> footprint_offsets;
    std::vector<WorldCell> expanded_cells;
};

struct BlueprintDoc {
    int schema_version = 0;
    std::string blueprint_id;
    int revision = 0;
    std::string template_map_key;
    std::string coordinate_version;
    double meters_per_cell = 0.0;
    std::vector<GridRectDoc> scope;
    std::vector<GridRectDoc> protected_zones;
    std::string default_policy = "KEEP";
    std::vector<TargetDoc> targets;

    bool is_in_scope(WorldCell c) const noexcept {
        for (const auto& r : scope) {
            if (r.contains(c)) return true;
        }
        return false;
    }

    bool is_in_protected(WorldCell c) const noexcept {
        for (const auto& r : protected_zones) {
            if (r.contains(c)) return true;
        }
        return false;
    }
};

Result<PackIndexRecord> parse_pack_index(std::string_view raw_json) {
    auto parsed = parse_json(raw_json);
    if (!parsed.ok() || !parsed.value.is_object()) {
        return Result<PackIndexRecord>::failure("index.json 不是合法 JSON 对象: " + parsed.error);
    }
    const auto& root = parsed.value;
    PackIndexRecord idx{};
    if (const auto sv = get_opt_int_any(root, "schemaVersion", "schema_version"); sv.has_value()) {
        idx.schema_version = *sv;
    }
    idx.active_pack_id = get_string_any(root, "activePackId", "active_pack_id");
    if (const auto* arr = root.find("packs"); arr != nullptr) {
        if (!arr->is_array()) {
            return Result<PackIndexRecord>::failure("index.json 字段 packs 必须为数组");
        }
        for (const auto& item : arr->as_array()) {
            if (!item.is_object()) continue;
            PackMetaRecord meta{};
            meta.pack_id = get_string_any(item, "packId", "pack_id");
            if (meta.pack_id.empty()) continue;
            meta.name = get_string_any(item, "name", "name", meta.pack_id);
            meta.source = normalize_pack_source_tag(get_string_any(item, "source", "source"));
            meta.island_type = get_string_any(item, "islandType", "island_type");
            meta.blueprint_id = get_string_any(item, "blueprintId", "blueprint_id");
            meta.revision = get_opt_int_any(item, "revision", "revision").value_or(0);
            meta.coordinate_version =
                get_string_any(item, "coordinateVersion", "coordinate_version", kCoordinateVersion);
            meta.updated_at_ms = get_opt_int64_any(item, "updatedAtMs", "updated_at_ms").value_or(0);
            idx.packs.push_back(std::move(meta));
        }
    }
    return Result<PackIndexRecord>::success(std::move(idx));
}

bool parse_rect_array(const JsonValue* arr, std::vector<GridRectDoc>& out, std::string& err) {
    if (arr == nullptr) return true;
    if (!arr->is_array()) {
        err = "矩形区域字段必须为数组";
        return false;
    }
    for (const auto& item : arr->as_array()) {
        if (!item.is_object()) {
            err = "矩形区域元素必须为对象";
            return false;
        }
        const auto gx = get_opt_int_any(item, "gx");
        const auto gz = get_opt_int_any(item, "gz");
        const auto w = get_opt_int_any(item, "width");
        const auto h = get_opt_int_any(item, "height");
        if (!gx || !gz || !w || !h) {
            err = "矩形区域缺少 gx/gz/width/height 整数属性";
            return false;
        }
        int end_x = 0;
        int end_z = 0;
        if ((*w > 0 && !checked_add_i32(*gx, *w, end_x)) ||
            (*h > 0 && !checked_add_i32(*gz, *h, end_z))) {
            err = "矩形区域坐标与尺寸之和超出 32 位整数安全范围";
            return false;
        }
        out.push_back(GridRectDoc{*gx, *gz, *w, *h});
    }
    return true;
}

Result<BlueprintDoc> parse_blueprint_document(std::string_view raw_json) {
    auto parsed = parse_json(raw_json);
    if (!parsed.ok() || !parsed.value.is_object()) {
        return Result<BlueprintDoc>::failure("蓝图文件 JSON 语法无效: " + parsed.error);
    }
    const auto& root = parsed.value;

    // 严禁可分享蓝图混入本机执行流水或玩家/单岛私有字段（对齐 BlueprintJsonCodec.kt）。
    static constexpr std::array<std::string_view, 7> kForbiddenTopKeys = {
        "executionJournal", "execution_journal", "journalEntries",
        "islandInstanceId", "island_instance_id", "accountKey", "account_key",
    };
    for (const auto forbidden : kForbiddenTopKeys) {
        if (root.contains(forbidden)) {
            return Result<BlueprintDoc>::failure("可分享蓝图禁止包含本机状态字段: " + std::string(forbidden));
        }
    }

    BlueprintDoc doc{};
    doc.schema_version = get_opt_int_any(root, "schemaVersion", "schema_version").value_or(0);
    doc.blueprint_id = get_string_any(root, "blueprintId", "blueprint_id");
    doc.revision = get_opt_int_any(root, "revision", "revision").value_or(0);
    doc.template_map_key = get_string_any(root, "templateMapKey", "template_map_key");
    doc.coordinate_version = get_string_any(root, "coordinateVersion", "coordinate_version");
    if (const auto* mpc = find_any(root, "metersPerCell", "meters_per_cell");
        mpc != nullptr && mpc->is_number()) {
        doc.meters_per_cell = mpc->as_double();
    }
    doc.default_policy = get_string_any(root, "defaultPolicy", "default_policy", "KEEP");

    std::string rect_err;
    if (!parse_rect_array(root.find("scope"), doc.scope, rect_err)) {
        return Result<BlueprintDoc>::failure("scope 解析失败: " + rect_err);
    }
    const JsonValue* prot_arr = root.find("protected");
    if (prot_arr == nullptr) prot_arr = find_any(root, "protectedZones", "protected_zones");
    if (!parse_rect_array(prot_arr, doc.protected_zones, rect_err)) {
        return Result<BlueprintDoc>::failure("protected 保护区解析失败: " + rect_err);
    }

    const auto* targets_v = root.find("targets");
    if (targets_v == nullptr || !targets_v->is_array()) {
        return Result<BlueprintDoc>::failure("蓝图缺少 targets 数组");
    }

    std::size_t total_expanded_cells = 0;
    for (const auto& t_val : targets_v->as_array()) {
        if (!t_val.is_object()) {
            return Result<BlueprintDoc>::failure("targets 数组元素必须为对象");
        }
        TargetDoc t{};
        t.id = get_string_any(t_val, "id");
        t.kind = to_lower_ascii(trim_ascii(get_string_any(t_val, "kind")));
        auto read_target_i32 = [&](std::string_view k1, std::string_view k2, int& out_v) -> bool {
            if (find_any(t_val, k1, k2) == nullptr) {
                out_v = 0;
                return true;
            }
            const auto parsed_v = get_opt_int_any(t_val, k1, k2);
            if (!parsed_v.has_value()) {
                return false;
            }
            out_v = *parsed_v;
            return true;
        };
        if (!read_target_i32("gx", {}, t.gx) ||
            !read_target_i32("gz", {}, t.gz) ||
            !read_target_i32("width", {}, t.width) ||
            !read_target_i32("height", {}, t.height) ||
            !read_target_i32("pivotOffsetGx", "pivot_offset_gx", t.pivot_offset_gx) ||
            !read_target_i32("pivotOffsetGz", "pivot_offset_gz", t.pivot_offset_gz)) {
            return Result<BlueprintDoc>::failure("蓝图目标 " + t.id + " 坐标或尺寸超出 32 位整数安全范围");
        }

        if (const auto* set_v = t_val.find("set"); set_v != nullptr && set_v->is_object()) {
            t.set.build_level = get_opt_int_any(*set_v, "buildLevel", "build_level");
            t.set.water_present = get_opt_bool_any(*set_v, "waterPresent", "water_present");
            if (const auto* tag_v = find_any(*set_v, "terrainTag", "terrain_tag");
                tag_v != nullptr && tag_v->is_string() && !tag_v->as_string().empty()) {
                t.set.terrain_tag = tag_v->as_string();
            }
            if (const auto* cat_v = find_any(*set_v, "catalogId", "catalog_id");
                cat_v != nullptr && cat_v->is_string() && !cat_v->as_string().empty()) {
                t.set.catalog_id = cat_v->as_string();
            }
            t.set.rotation_deg = get_opt_int_any(*set_v, "rotationDeg", "rotation_deg");
            if (const auto* mat_v = find_any(*set_v, "materialId", "material_id");
                mat_v != nullptr && mat_v->is_string() && !mat_v->as_string().empty()) {
                t.set.material_id = mat_v->as_string();
            }
            if (const auto* col_v = find_any(*set_v, "colorId", "color_id");
                col_v != nullptr && col_v->is_string() && !col_v->as_string().empty()) {
                t.set.color_id = col_v->as_string();
            }
            if (const auto* st_v = find_any(*set_v, "stampId", "stamp_id");
                st_v != nullptr && st_v->is_string() && !st_v->as_string().empty()) {
                t.set.stamp_id = st_v->as_string();
            }
            t.set.brush_size = get_opt_int_any(*set_v, "brushSize", "brush_size");
            if (const auto* extra_v = find_any(*set_v, "extraAttributes", "extra_attributes");
                extra_v != nullptr && extra_v->is_object()) {
                for (const auto& [ek, ev] : extra_v->as_object()) {
                    if (ev.is_string()) {
                        t.set.extra_attributes.emplace(ek, ev.as_string());
                    }
                }
            }
        }

        if (const auto* deps_v = find_any(t_val, "dependsOn", "depends_on");
            deps_v != nullptr && deps_v->is_array()) {
            for (const auto& d : deps_v->as_array()) {
                if (d.is_string() && !d.as_string().empty()) {
                    t.depends_on.push_back(d.as_string());
                }
            }
        }

        if (const auto* offs_v = find_any(t_val, "footprintOffsets", "footprint_offsets");
            offs_v != nullptr && offs_v->is_array()) {
            for (const auto& o : offs_v->as_array()) {
                if (!o.is_object()) continue;
                const auto ox = get_opt_int_any(o, "gx");
                const auto oz = get_opt_int_any(o, "gz");
                if (ox && oz) {
                    t.footprint_offsets.push_back(WorldCell{*ox, *oz});
                }
            }
        }

        if (t.width > 0 && t.height > 0) {
            std::set<WorldCell, WorldCellLess> dedup;
            if (!t.footprint_offsets.empty()) {
                int px = 0;
                int pz = 0;
                if (!checked_add_i32(t.gx, t.pivot_offset_gx, px) ||
                    !checked_add_i32(t.gz, t.pivot_offset_gz, pz)) {
                    return Result<BlueprintDoc>::failure(
                        "蓝图目标 " + t.id + " 锚点偏移超出 32 位整数安全范围");
                }
                for (const auto& off : t.footprint_offsets) {
                    int cx = 0;
                    int cz = 0;
                    if (!checked_add_i32(px, off.gx, cx) || !checked_add_i32(pz, off.gz, cz)) {
                        return Result<BlueprintDoc>::failure(
                            "蓝图目标 " + t.id + " 占地格坐标超出 32 位整数安全范围");
                    }
                    const WorldCell c{cx, cz};
                    if (dedup.insert(c).second) {
                        if (total_expanded_cells + t.expanded_cells.size() >= kMaxTotalBlueprintCells) {
                            return Result<BlueprintDoc>::failure("蓝图展开总格数超过安全上限（50000 格）");
                        }
                        t.expanded_cells.push_back(c);
                    }
                }
            } else {
                int end_x = 0;
                int end_z = 0;
                if (!checked_add_i32(t.gx, t.width, end_x) ||
                    !checked_add_i32(t.gz, t.height, end_z)) {
                    return Result<BlueprintDoc>::failure(
                        "蓝图目标 " + t.id + " 矩形范围超出 32 位整数安全范围");
                }
                // 使用 uint64_t 校验面积上限，杜绝 32 位 ABI（armeabi-v7a）下 size_t 乘法回绕绕过 50000 格护栏。
                const std::uint64_t area =
                    static_cast<std::uint64_t>(t.width) * static_cast<std::uint64_t>(t.height);
                const std::uint64_t remaining =
                    (total_expanded_cells <= kMaxTotalBlueprintCells)
                        ? static_cast<std::uint64_t>(kMaxTotalBlueprintCells - total_expanded_cells)
                        : 0u;
                if (area > remaining) {
                    return Result<BlueprintDoc>::failure("蓝图展开总格数超过安全上限（50000 格）");
                }
                t.expanded_cells.reserve(static_cast<std::size_t>(area));
                for (int z = t.gz; z < end_z; ++z) {
                    for (int x = t.gx; x < end_x; ++x) {
                        t.expanded_cells.push_back(WorldCell{x, z});
                    }
                }
            }
            total_expanded_cells += t.expanded_cells.size();
            if (total_expanded_cells > kMaxTotalBlueprintCells) {
                return Result<BlueprintDoc>::failure("蓝图展开总格数超过安全上限（50000 格）");
            }
        }

        doc.targets.push_back(std::move(t));
    }

    return Result<BlueprintDoc>::success(std::move(doc));
}

// --------------------------- 只读本机 ExecutionJournal 检查 ---------------------------

std::map<std::string, BlueprintCellState> load_unconfirmed_journal_targets(
    const fs::path& blueprints_dir,
    const std::string& blueprint_id,
    int revision) {
    std::map<std::string, BlueprintCellState> unconfirmed;
    const fs::path journal_path = blueprints_dir / "journal.json";
    auto raw = read_text_file_bounded(journal_path, kMaxBlueprintJsonBytes);
    if (!raw.ok()) return unconfirmed;
    auto parsed = parse_json(raw.value);
    if (!parsed.ok() || !parsed.value.is_object()) return unconfirmed;
    const auto* entries = parsed.value.find("entries");
    if (entries == nullptr || !entries->is_array()) return unconfirmed;

    // 按 (islandInstanceId, targetId, step) 保留最后一条记录，与 ExecutionJournal.findUnconfirmedEntry 一致。
    struct JournalStatus {
        std::string target_id;
        std::string submission_status;
        std::string observation_result;
    };
    std::map<std::string, JournalStatus> latest_by_key;
    for (const auto& entry : entries->as_array()) {
        if (!entry.is_object()) continue;
        const auto* key_v = entry.find("key");
        if (key_v == nullptr || !key_v->is_object()) continue;
        const std::string bp_id = get_string_any(*key_v, "blueprintId", "blueprint_id");
        const int rev = get_opt_int_any(*key_v, "revision").value_or(0);
        if (bp_id != blueprint_id || rev != revision) continue;
        const std::string island = get_string_any(*key_v, "islandInstanceId", "island_instance_id");
        const std::string tid = get_string_any(*key_v, "targetId", "target_id");
        const int step = get_opt_int_any(*key_v, "step").value_or(0);
        if (tid.empty()) continue;
        const std::string composite = island + "::" + tid + "::" + std::to_string(step);
        latest_by_key[composite] = JournalStatus{
            tid,
            get_string_any(entry, "submissionStatus", "submission_status"),
            get_string_any(entry, "observationResult", "observation_result"),
        };
    }

    for (const auto& [_, st] : latest_by_key) {
        if (st.submission_status == "INTENT_RECORDED" ||
            st.submission_status == "SUBMITTED_WAITING_SYNC" ||
            st.observation_result == "WAITING_SYNC") {
            unconfirmed[st.target_id] = BlueprintCellState::WaitingSync;
        } else if (st.submission_status == "UNCONFIRMED_UNKNOWN" ||
                   st.observation_result == "UNKNOWN") {
            unconfirmed.emplace(st.target_id, BlueprintCellState::Unknown);
        }
    }
    return unconfirmed;
}

// --------------------------- 只读 BPP 快照定位与格网几何索引 ---------------------------

fs::path follow_snapshot_pointer_readonly(const fs::path& dir) {
    std::error_code ec;
    if (dir.empty() || !fs::is_directory(dir, ec)) return {};
    if (fs::is_regular_file(dir / "blueprint_manifest.json", ec)) {
        return dir;
    }
    const fs::path cur_ptr = dir / "current_snapshot.json";
    if (fs::is_regular_file(cur_ptr, ec)) {
        auto raw = read_text_file_bounded(cur_ptr, 256u * 1024u);
        if (raw.ok()) {
            auto j = parse_json(raw.value);
            if (j.ok() && j.value.is_object()) {
                const std::string rel = get_string_any(j.value, "relative_dir", "relativeDir");
                if (is_safe_relative_subpath(rel)) {
                    const fs::path target = (dir / rel).lexically_normal();
                    if (fs::is_directory(target, ec) &&
                        fs::is_regular_file(target / "blueprint_manifest.json", ec)) {
                        return target;
                    }
                }
            }
        }
    }
    return {};
}

fs::path discover_readonly_snapshot_dir(const BlueprintBuildContext& ctx,
                                        const BlueprintBuildConfig& cfg,
                                        const fs::path& overrides_dir) {
    if (!cfg.snapshot_dir.empty()) {
        if (const fs::path p = follow_snapshot_pointer_readonly(cfg.snapshot_dir); !p.empty()) return p;
        std::error_code ec;
        if (fs::is_directory(cfg.snapshot_dir, ec)) return cfg.snapshot_dir;
        return {};
    }
    if (!ctx.snapshot_dir.empty()) {
        if (const fs::path p = follow_snapshot_pointer_readonly(ctx.snapshot_dir); !p.empty()) return p;
        std::error_code ec;
        if (fs::is_directory(ctx.snapshot_dir, ec)) return ctx.snapshot_dir;
        return {};
    }
    if (overrides_dir.empty()) return {};

    const std::array<fs::path, 3> candidates = {
        overrides_dir / "blueprints" / "snapshots",
        overrides_dir / "blueprints" / "snapshot",
        overrides_dir.parent_path() / "cache" / "bpp_snapshot",
    };
    for (const auto& cand : candidates) {
        if (const fs::path p = follow_snapshot_pointer_readonly(cand); !p.empty()) {
            return p;
        }
    }
    return {};
}

std::optional<WorldGridSpec> pre_read_manifest_grid_spec(const fs::path& snap_dir) {
    auto raw = read_text_file_bounded(snap_dir / "blueprint_manifest.json", 512u * 1024u);
    if (!raw.ok()) return std::nullopt;
    auto parsed = parse_json(raw.value);
    if (!parsed.ok() || !parsed.value.is_object()) return std::nullopt;
    const auto* wg = parsed.value.find("world_grid");
    if (wg == nullptr || !wg->is_object()) return std::nullopt;
    return detail::parse_world_grid_json(
        *wg, get_string_any(parsed.value, "coordinate_version", "coordinateVersion", kCoordinateVersion));
}

bool point_in_poly_xz(double x, double z, const std::vector<std::array<float, 3>>& pts) {
    const std::size_t n = pts.size();
    if (n < 3u) return false;
    bool inside = false;
    for (std::size_t i = 0, j = n - 1; i < n; j = i++) {
        const double xi = static_cast<double>(pts[i][0]);
        const double zi = static_cast<double>(pts[i][2]);
        const double xj = static_cast<double>(pts[j][0]);
        const double zj = static_cast<double>(pts[j][2]);
        const bool straddle = (zi > z) != (zj > z);
        if (straddle) {
            const double x_int = (xj - xi) * (z - zi) / (zj - zi) + xi;
            if (x < x_int) inside = !inside;
        }
    }
    return inside;
}

struct SnapshotCellIndex {
    bool valid = false;
    WorldGridSpec grid{};
    std::array<LayerAvailability, kSnapshotLayerCount> avail{};
    std::array<std::set<WorldCell, WorldCellLess>, kSnapshotLayerCount> btid_cells{};
    std::set<WorldCell, WorldCellLess> nav_covered_cells;
    const UblkTerrainData* fresh_ublk = nullptr;

    bool is_layer_known(SnapshotLayerKind kind) const noexcept {
        const auto a = avail[static_cast<std::size_t>(kind)];
        return a == LayerAvailability::PRESENT || a == LayerAvailability::KNOWN_EMPTY;
    }

    bool has_btid_cell(SnapshotLayerKind kind, WorldCell c) const {
        return btid_cells[static_cast<std::size_t>(kind)].count(c) > 0u;
    }

    bool in_grid(WorldCell c) const noexcept {
        const std::int64_t cx = static_cast<std::int64_t>(c.gx);
        const std::int64_t cz = static_cast<std::int64_t>(c.gz);
        const std::int64_t x0 = static_cast<std::int64_t>(grid.gx_min);
        const std::int64_t z0 = static_cast<std::int64_t>(grid.gz_min);
        return cx >= x0 && cx < (x0 + static_cast<std::int64_t>(grid.width)) &&
               cz >= z0 && cz < (z0 + static_cast<std::int64_t>(grid.height));
    }
};

SnapshotCellIndex build_snapshot_cell_index(const WorldSnapshot& snap) {
    SnapshotCellIndex idx{};
    idx.grid = snap.world_grid;
    for (std::size_t i = 0; i < kSnapshotLayerCount; ++i) {
        idx.avail[i] = snap.layers[i].availability;
    }
    if (snap.validity != SnapshotValidity::VALID || !snap.world_grid.is_valid()) {
        return idx;
    }
    idx.valid = true;
    if (snap.ublk_fresh && snap.parsed_ublk.has_value() && snap.parsed_ublk->valid()) {
        idx.fresh_ublk = &(*snap.parsed_ublk);
    }
    for (const auto& [kind, btid] : snap.parsed_btids) {
        auto& dst = idx.btid_cells[static_cast<std::size_t>(kind)];
        for (const auto& c : btid.unique_cells) {
            dst.insert(WorldCell{static_cast<int>(c.gx), static_cast<int>(c.gz)});
        }
    }
    if (snap.parsed_navmesh.has_value() && !snap.parsed_navmesh->surfaces.empty()) {
        const auto& s0 = snap.parsed_navmesh->surfaces.front();
        const WorldGridTransform xform(snap.world_grid);
        for (const auto& [_, tile] : s0.tiles) {
            for (const auto& poly : tile.polygons) {
                if (poly.vertices.size() < 3u) continue;
                double min_x = poly.vertices[0][0], max_x = poly.vertices[0][0];
                double min_z = poly.vertices[0][2], max_z = poly.vertices[0][2];
                for (const auto& v : poly.vertices) {
                    min_x = std::min(min_x, static_cast<double>(v[0]));
                    max_x = std::max(max_x, static_cast<double>(v[0]));
                    min_z = std::min(min_z, static_cast<double>(v[2]));
                    max_z = std::max(max_z, static_cast<double>(v[2]));
                }
                const int gx0 = std::max(
                    snap.world_grid.gx_min,
                    static_cast<int>(std::floor(min_x / snap.world_grid.meters_per_cell + snap.world_grid.origin_gx)));
                const int gx1 = std::min(
                    snap.world_grid.gx_min + snap.world_grid.width - 1,
                    static_cast<int>(std::floor(max_x / snap.world_grid.meters_per_cell + snap.world_grid.origin_gx)));
                const int gz0 = std::max(
                    snap.world_grid.gz_min,
                    static_cast<int>(std::floor(min_z / snap.world_grid.meters_per_cell + snap.world_grid.origin_gz)));
                const int gz1 = std::min(
                    snap.world_grid.gz_min + snap.world_grid.height - 1,
                    static_cast<int>(std::floor(max_z / snap.world_grid.meters_per_cell + snap.world_grid.origin_gz)));
                for (int gz = gz0; gz <= gz1; ++gz) {
                    for (int gx = gx0; gx <= gx1; ++gx) {
                        const WorldCell cell{gx, gz};
                        if (idx.nav_covered_cells.count(cell) > 0u) continue;
                        const auto center = xform.cell_to_world_center(cell);
                        if (center.ok && point_in_poly_xz(center.value.x, center.value.z, poly.vertices)) {
                            idx.nav_covered_cells.insert(cell);
                        }
                    }
                }
            }
        }
    }
    return idx;
}

BlueprintCellState classify_terrain_cell(const SnapshotCellIndex& snap,
                                         WorldCell cell,
                                         const TargetSetDoc& expected) {
    if (!snap.valid) return BlueprintCellState::Unknown;
    if (!snap.in_grid(cell)) return BlueprintCellState::Blocked;

    const bool open_known = snap.is_layer_known(SnapshotLayerKind::OpenArea);
    const bool nav_known = snap.is_layer_known(SnapshotLayerKind::Navmesh);
    if (!open_known || !nav_known) return BlueprintCellState::Unknown;

    const bool in_open = snap.has_btid_cell(SnapshotLayerKind::OpenArea, cell);
    const bool in_nav = snap.nav_covered_cells.count(cell) > 0u;
    const bool in_cliff = snap.is_layer_known(SnapshotLayerKind::Cliff) &&
                          snap.has_btid_cell(SnapshotLayerKind::Cliff, cell);
    const bool in_fishing = snap.is_layer_known(SnapshotLayerKind::Fishing) &&
                            snap.has_btid_cell(SnapshotLayerKind::Fishing, cell);
    const bool in_river = snap.is_layer_known(SnapshotLayerKind::RiverBank) &&
                          snap.has_btid_cell(SnapshotLayerKind::RiverBank, cell);
    const bool in_sea = snap.is_layer_known(SnapshotLayerKind::SeaCatchingArea) &&
                        snap.has_btid_cell(SnapshotLayerKind::SeaCatchingArea, cell);

    bool any_checked = false;
    bool any_unknown = false;
    bool any_pending = false;

    if (expected.water_present.has_value()) {
        any_checked = true;
        const bool water_known = snap.is_layer_known(SnapshotLayerKind::Fishing) ||
                                 snap.is_layer_known(SnapshotLayerKind::RiverBank) ||
                                 snap.is_layer_known(SnapshotLayerKind::SeaCatchingArea);
        if (!water_known) {
            any_unknown = true;
        } else {
            const bool obs_water = in_fishing || in_river || in_sea;
            if (obs_water != *expected.water_present) {
                any_pending = true;
            }
        }
    }

    if (expected.build_level.has_value()) {
        any_checked = true;
        if (!snap.is_layer_known(SnapshotLayerKind::Cliff)) {
            any_unknown = true;
        } else if (*expected.build_level == 0) {
            if (in_cliff) {
                any_pending = true;
            } else if (!in_open) {
                any_unknown = true;
            }
        } else if (*expected.build_level == 1) {
            if (!in_cliff) {
                any_pending = true;
            }
        } else {
            // BTID 无法分辨 2 层及以上台地高度，诚实标 UNKNOWN 绝不伪判已完成。
            any_unknown = true;
        }
    }

    if (expected.terrain_tag.has_value()) {
        any_checked = true;
        const std::string tag = to_lower_ascii(trim_ascii(*expected.terrain_tag));
        if (tag == "farmland" || tag == "farm") {
            if (!snap.is_layer_known(SnapshotLayerKind::Farmland)) {
                any_unknown = true;
            } else if (!snap.has_btid_cell(SnapshotLayerKind::Farmland, cell)) {
                if (in_open) {
                    any_pending = true;
                } else {
                    return BlueprintCellState::Blocked;
                }
            }
        } else if (tag == "beach") {
            if (!snap.is_layer_known(SnapshotLayerKind::Beach)) {
                any_unknown = true;
            } else if (!snap.has_btid_cell(SnapshotLayerKind::Beach, cell)) {
                any_pending = true;
            }
        } else if (tag == "cliff") {
            if (!snap.is_layer_known(SnapshotLayerKind::Cliff)) {
                any_unknown = true;
            } else if (!in_cliff) {
                any_pending = true;
            }
        } else if (tag == "cleared" || tag == "open") {
            if (!in_open) {
                return BlueprintCellState::Blocked;
            }
            if (!in_nav) {
                any_pending = true;
            }
        } else {
            // 铺砖/装饰地皮等无法仅靠 BTID 证实已铺设，在可建设空地上记为 PENDING，不可建设处记 BLOCKED。
            if (in_open) {
                any_pending = true;
            } else if (in_cliff || in_fishing || in_sea) {
                return BlueprintCellState::Blocked;
            } else {
                any_unknown = true;
            }
        }
    }

    if (expected.material_id.has_value()) {
        any_checked = true;
        if (!in_open) {
            if (in_cliff || in_fishing || in_sea) {
                return BlueprintCellState::Blocked;
            }
            any_unknown = true;
        } else {
            bool ublk_same_material = false;
            if (snap.fresh_ublk != nullptr && !expected.stamp_id.has_value()) {
                const auto exp_f8 = ublk_known_field8_id_for_material(*expected.material_id);
                if (exp_f8.has_value() && *exp_f8 != 0u) {
                    const auto act_f8 = snap.fresh_ublk->road_at_world_xy(cell.gx, cell.gz);
                    if (act_f8.has_value() && *act_f8 == *exp_f8) {
                        ublk_same_material = true;
                    }
                }
            }
            if (!ublk_same_material) {
                any_pending = true;
            }
        }
    }

    if (!any_checked) {
        // 仅含 extraAttributes（如 operation）且未声明具体观测属性时，保守处理绝不误判已完工。
        if (in_open) return BlueprintCellState::Pending;
        return BlueprintCellState::Unknown;
    }
    if (any_unknown) return BlueprintCellState::Unknown;
    if (any_pending) return BlueprintCellState::Pending;
    return BlueprintCellState::AlreadyPresent;
}

BlueprintCellState classify_object_target(const SnapshotCellIndex& snap, const TargetDoc& target) {
    if (!snap.valid) return BlueprintCellState::Unknown;
    if (!snap.is_layer_known(SnapshotLayerKind::OpenArea) ||
        !snap.is_layer_known(SnapshotLayerKind::Navmesh)) {
        return BlueprintCellState::Unknown;
    }
    bool all_open_and_nav = !target.expanded_cells.empty();
    bool any_hole_in_open = false;
    for (const auto& c : target.expanded_cells) {
        if (!snap.in_grid(c)) return BlueprintCellState::Blocked;
        const bool in_open = snap.has_btid_cell(SnapshotLayerKind::OpenArea, c);
        if (!in_open) return BlueprintCellState::Blocked;
        if (snap.nav_covered_cells.count(c) == 0u) {
            all_open_and_nav = false;
            any_hole_in_open = true;
        }
    }
    // BTID/NVDB 仅能确认碰撞孔洞而无法核实家具型号：有孔洞时严禁伪判 ALREADY_PRESENT/VERIFIED，诚实记 UNKNOWN。
    if (any_hole_in_open) return BlueprintCellState::Unknown;
    if (all_open_and_nav) return BlueprintCellState::Pending;
    return BlueprintCellState::Unknown;
}

void increment_progress(BlueprintProgressSummary& p, BlueprintCellState state) noexcept {
    ++p.total_targets;
    switch (state) {
    case BlueprintCellState::AlreadyPresent: ++p.already_present; break;
    case BlueprintCellState::Pending: ++p.pending; break;
    case BlueprintCellState::Unknown: ++p.unknown; break;
    case BlueprintCellState::WaitingSync: ++p.waiting_sync; break;
    case BlueprintCellState::Blocked: ++p.blocked; break;
    case BlueprintCellState::Misplaced: ++p.misplaced; break;
    case BlueprintCellState::Verified: ++p.verified; break;
    case BlueprintCellState::Conflict: ++p.conflict; break;
    }
}

void push_unique_str(std::vector<std::string>& dst, std::string val) {
    if (val.empty()) return;
    if (std::find(dst.begin(), dst.end(), val) == dst.end()) {
        dst.push_back(std::move(val));
    }
}

} // namespace

// --------------------------- 枚举与配置字符串转换 ---------------------------

std::string_view to_string(BlueprintSourceFilter source) noexcept {
    switch (source) {
    case BlueprintSourceFilter::ActivePack: return "active_pack";
    case BlueprintSourceFilter::UserUpload: return "user_upload";
    case BlueprintSourceFilter::AiMcp: return "ai_mcp";
    }
    return "active_pack";
}

std::optional<BlueprintSourceFilter> blueprint_source_from_string(std::string_view text) noexcept {
    const std::string low = to_lower_ascii(trim_ascii(text));
    if (low == "active_pack") return BlueprintSourceFilter::ActivePack;
    if (low == "user_upload") return BlueprintSourceFilter::UserUpload;
    if (low == "ai_mcp") return BlueprintSourceFilter::AiMcp;
    return std::nullopt;
}

std::string_view to_string(BlueprintExecutionMode mode) noexcept {
    switch (mode) {
    case BlueprintExecutionMode::DryRun: return "dry_run";
    case BlueprintExecutionMode::VerifiedBatch: return "verified_batch";
    }
    return "dry_run";
}

std::optional<BlueprintExecutionMode> blueprint_execution_mode_from_string(std::string_view text) noexcept {
    const std::string low = to_lower_ascii(trim_ascii(text));
    if (low == "dry_run") return BlueprintExecutionMode::DryRun;
    if (low == "verified_batch") return BlueprintExecutionMode::VerifiedBatch;
    return std::nullopt;
}

std::string_view to_string(BlueprintConflictPolicy policy) noexcept {
    switch (policy) {
    case BlueprintConflictPolicy::PauseOnAny: return "pause_on_any";
    case BlueprintConflictPolicy::SkipUnknownSafeOnly: return "skip_unknown_safe_only";
    }
    return "pause_on_any";
}

std::optional<BlueprintConflictPolicy> blueprint_conflict_policy_from_string(std::string_view text) noexcept {
    const std::string low = to_lower_ascii(trim_ascii(text));
    if (low == "pause_on_any") return BlueprintConflictPolicy::PauseOnAny;
    if (low == "skip_unknown" || low == "skip_unknown_safe_only") {
        return BlueprintConflictPolicy::SkipUnknownSafeOnly;
    }
    return std::nullopt;
}

std::string_view to_string(BlueprintCellState state) noexcept {
    switch (state) {
    case BlueprintCellState::AlreadyPresent: return "ALREADY_PRESENT";
    case BlueprintCellState::Pending: return "PENDING";
    case BlueprintCellState::Unknown: return "UNKNOWN";
    case BlueprintCellState::WaitingSync: return "WAITING_SYNC";
    case BlueprintCellState::Blocked: return "BLOCKED";
    case BlueprintCellState::Misplaced: return "MISPLACED";
    case BlueprintCellState::Verified: return "VERIFIED";
    case BlueprintCellState::Conflict: return "CONFLICT";
    }
    return "UNKNOWN";
}

bool is_safe_blueprint_pack_id(std::string_view pack_id) noexcept {
    if (pack_id.empty() || pack_id.size() > kMaxPackIdLength) return false;
    if (pack_id.find("..") != std::string_view::npos) return false;
    if (!is_ascii_alnum(pack_id.front())) return false;
    for (const char c : pack_id) {
        if (!is_ascii_alnum(c) && c != '.' && c != '_' && c != '-') {
            return false;
        }
    }
    if (contains_raw_uid_pattern(pack_id)) return false;
    return true;
}

BlueprintCalibrationGate evaluate_b1_b3_calibration_gate() noexcept {
    BlueprintCalibrationGate gate{};
    gate.status = "BLOCKED_CALIBRATION_REQUIRED";
    gate.passed = false;
    gate.dry_run_allowed = true;
    gate.live_write_allowed = false;
    gate.message = std::string(kCalibrationGateBlockedMessageCn);
    return gate;
}

// --------------------------- 配置解析与上下文辅助 ---------------------------

BlueprintBuildConfig BlueprintBuildConfig::from_json(std::string_view json_text) {
    BlueprintBuildConfig cfg{};
    const std::string trimmed = trim_ascii(json_text);
    if (trimmed.empty()) return cfg;

    auto parsed = parse_json(trimmed);
    if (!parsed.ok() || !parsed.value.is_object()) {
        cfg.parse_ok = false;
        cfg.parse_error = "蓝图任务参数不是合法 JSON 对象: " + parsed.error;
        return cfg;
    }
    const auto& obj = parsed.value;

    if (const auto* v = obj.find("blueprint_source"); v != nullptr) {
        if (!v->is_string()) {
            cfg.parse_ok = false;
            cfg.parse_error = "参数 blueprint_source 必须为字符串";
            return cfg;
        }
        const auto parsed_src = blueprint_source_from_string(v->as_string());
        if (!parsed_src.has_value()) {
            cfg.parse_ok = false;
            cfg.parse_error = "非法 blueprint_source 取值: " + v->as_string();
            return cfg;
        }
        cfg.blueprint_source = *parsed_src;
    }

    if (const auto* v = obj.find("execution_mode"); v != nullptr) {
        if (!v->is_string()) {
            cfg.parse_ok = false;
            cfg.parse_error = "参数 execution_mode 必须为字符串";
            return cfg;
        }
        const auto parsed_mode = blueprint_execution_mode_from_string(v->as_string());
        if (!parsed_mode.has_value()) {
            cfg.parse_ok = false;
            cfg.parse_error = "非法 execution_mode 取值: " + v->as_string();
            return cfg;
        }
        cfg.execution_mode = *parsed_mode;
    }

    if (const auto* v = obj.find("batch_limit"); v != nullptr) {
        if (v->is_number()) {
            cfg.batch_limit =
                std::clamp(v->as_int(kBlueprintBuildDefaultBatchLimit),
                           kBlueprintBuildMinBatchLimit, kBlueprintBuildMaxBatchLimit);
        } else if (v->is_string()) {
            const auto parsed_n = ::petit::common::parse_int(v->as_string());
            if (!parsed_n.has_value()) {
                cfg.parse_ok = false;
                cfg.parse_error = "非法 batch_limit 取值: " + v->as_string();
                return cfg;
            }
            cfg.batch_limit =
                std::clamp(*parsed_n, kBlueprintBuildMinBatchLimit, kBlueprintBuildMaxBatchLimit);
        }
    }

    if (const auto* v = obj.find("conflict_policy"); v != nullptr) {
        if (!v->is_string()) {
            cfg.parse_ok = false;
            cfg.parse_error = "参数 conflict_policy 必须为字符串";
            return cfg;
        }
        const auto parsed_policy = blueprint_conflict_policy_from_string(v->as_string());
        if (!parsed_policy.has_value()) {
            cfg.parse_ok = false;
            cfg.parse_error = "非法 conflict_policy 取值: " + v->as_string();
            return cfg;
        }
        cfg.conflict_policy = *parsed_policy;
    }

    if (const auto* v = obj.find("verify_island_match"); v != nullptr && v->is_bool()) {
        cfg.verify_island_match = v->as_bool();
    }

    cfg.pack_id = trim_ascii(get_string_any(obj, "pack_id", "packId"));
    cfg.target_package = trim_ascii(get_string_any(obj, "target_package", "package"));
    cfg.island_id = trim_ascii(get_string_any(obj, "island_id", "islandId"));

    if (const auto* v = find_any(obj, "navigate_to_target", "navigateToTarget"); v != nullptr && v->is_bool()) {
        cfg.navigate_to_target = v->as_bool();
    }
    if (const auto* v = find_any(obj, "require_map_navigation", "requireMapNavigation"); v != nullptr && v->is_bool()) {
        cfg.require_map_navigation = v->as_bool();
    }
    if (const auto* v = find_any(obj, "nav_timeout_s", "navTimeoutS"); v != nullptr && v->is_number()) {
        cfg.nav_timeout_s = std::clamp(v->as_double(150.0), 15.0, 600.0);
    }
    if (const auto density = to_lower_ascii(trim_ascii(get_string_any(obj, "map_checkpoint_density", "mapCheckpointDensity")));
        density == "low" || density == "medium" || density == "high") {
        cfg.map_checkpoint_density = density;
    }
    if (const auto* v = find_any(obj, "auto_jump", "autoJump"); v != nullptr && v->is_bool()) {
        cfg.auto_jump = v->as_bool();
    }
    if (const auto* v = find_any(obj, "max_cells_per_session", "maxCellsPerSession"); v != nullptr && v->is_number()) {
        cfg.max_cells_per_session = std::clamp(v->as_int(0), 0, 2000);
    }

    const std::string ov = trim_ascii(get_string_any(obj, "overrides_dir", "overridesDir"));
    if (!ov.empty()) cfg.overrides_dir = fs::path(ov);
    const std::string sd = trim_ascii(get_string_any(obj, "snapshot_dir", "snapshotDir"));
    if (!sd.empty()) cfg.snapshot_dir = fs::path(sd);

    cfg.expected_account_key = trim_ascii(get_string_any(obj, "expected_account_key"));
    cfg.expected_island_instance_id = trim_ascii(get_string_any(obj, "expected_island_instance_id"));
    cfg.expected_game_version = trim_ascii(get_string_any(obj, "expected_game_version"));
    return cfg;
}

bool BlueprintBuildContext::should_stop() const {
    return is_stopping && is_stopping();
}

void BlueprintBuildContext::emit_log(std::string_view msg) const {
    if (log && !msg.empty()) {
        log(msg);
    }
}

// --------------------------- 主执行入口（严格只读、零盲点触控） ---------------------------

BlueprintBuildResult run_planet_blueprint_build(const BlueprintBuildContext& ctx,
                                                const BlueprintBuildConfig& cfg) {
    PETIT_OP_ROUND(::petit::common::current_op_tracer());
    PETIT_OP_SPAN(::petit::common::OpCategory::Action, "blueprint_build");
    BlueprintBuildResult res{};
    res.zero_touch_guaranteed = true;
    res.calibration_gate = evaluate_b1_b3_calibration_gate();

    auto fail_with = [&](std::string code, std::string msg, bool is_warn = false) -> BlueprintBuildResult {
        res.ok = false;
        res.stop_code = std::move(code);
        res.message = std::move(msg);
        ctx.emit_log(std::string(is_warn ? "[warn] " : "[err] ") + res.message);
        return res;
    };

    if (ctx.should_stop()) {
        return fail_with("stopped", "星球蓝图任务收到停止信号，已安全退出（零触控）", true);
    }
    if (!cfg.parse_ok) {
        return fail_with("invalid_config", "星球蓝图任务参数无效：" + cfg.parse_error);
    }
    if (!cfg.pack_id.empty() && !is_safe_blueprint_pack_id(cfg.pack_id)) {
        return fail_with("invalid_pack_id", "非法蓝图包 ID（拒绝路径穿越或禁用标识）：" + cfg.pack_id);
    }

    // 1. 解析 <overrides_dir>/blueprints/index.json 并按 blueprint_source / pack_id 选包。
    const fs::path overrides_dir = resolve_overrides_dir(ctx, cfg);
    if (overrides_dir.empty()) {
        return fail_with("no_blueprint_pack",
                         "未定位到 overrides 持久化目录，无法加载星球蓝图包；请检查运行环境配置");
    }
    const fs::path blueprints_dir = overrides_dir / "blueprints";
    const fs::path index_path = blueprints_dir / "index.json";
    auto index_raw = read_text_file_bounded(index_path, kMaxBlueprintJsonBytes);
    if (!index_raw.ok()) {
        return fail_with("no_blueprint_pack",
                         "未找到蓝图包索引（overrides/blueprints/index.json），请先在蓝图管理上传 JSON/ZIP 或由 AI/MCP 创建蓝图包");
    }
    auto index_res = parse_pack_index(index_raw.value);
    if (!index_res.ok()) {
        return fail_with("invalid_index_json", "蓝图索引损坏：" + index_res.error);
    }
    const PackIndexRecord& index = index_res.value;

    const PackMetaRecord* selected = nullptr;
    if (!cfg.pack_id.empty()) {
        for (const auto& meta : index.packs) {
            if (meta.pack_id == cfg.pack_id) {
                selected = &meta;
                break;
            }
        }
        if (selected == nullptr) {
            return fail_with("pack_not_found", "蓝图索引中未找到指定蓝图包：" + cfg.pack_id);
        }
        if (!pack_source_matches_filter(selected->source, cfg.blueprint_source)) {
            return fail_with("source_filter_mismatch",
                             "指定蓝图包 " + selected->pack_id + " 来源为 " + selected->source +
                                 "，与当前来源筛选（" + std::string(to_string(cfg.blueprint_source)) + "）不匹配");
        }
    } else if (cfg.blueprint_source == BlueprintSourceFilter::ActivePack) {
        if (index.active_pack_id.empty()) {
            return fail_with("no_active_pack",
                             "当前未激活任何星球蓝图包，请先在蓝图管理中激活目标蓝图包");
        }
        for (const auto& meta : index.packs) {
            if (meta.pack_id == index.active_pack_id) {
                selected = &meta;
                break;
            }
        }
        if (selected == nullptr) {
            return fail_with("pack_not_found",
                             "当前激活蓝图包在索引中缺失：" + index.active_pack_id);
        }
    } else {
        // 按来源筛选（user_upload / ai_mcp）：当前激活包命中来源则优先，否则取该来源最新更新包。
        if (!index.active_pack_id.empty()) {
            for (const auto& meta : index.packs) {
                if (meta.pack_id == index.active_pack_id &&
                    pack_source_matches_filter(meta.source, cfg.blueprint_source)) {
                    selected = &meta;
                    break;
                }
            }
        }
        if (selected == nullptr) {
            for (const auto& meta : index.packs) {
                if (!pack_source_matches_filter(meta.source, cfg.blueprint_source)) continue;
                if (selected == nullptr || meta.updated_at_ms > selected->updated_at_ms ||
                    (meta.updated_at_ms == selected->updated_at_ms && meta.pack_id < selected->pack_id)) {
                    selected = &meta;
                }
            }
        }
        if (selected == nullptr) {
            return fail_with("no_matching_source_pack",
                             "未找到符合来源筛选（" + std::string(to_string(cfg.blueprint_source)) +
                                 "）的蓝图包，请先导入或创建对应来源蓝图包");
        }
    }

    if (!is_safe_blueprint_pack_id(selected->pack_id)) {
        return fail_with("invalid_pack_id", "索引中的蓝图包 ID 非法：" + selected->pack_id);
    }

    res.pack_id = selected->pack_id;
    res.pack_name = selected->name;
    res.pack_source = selected->source.empty() ? "UNKNOWN" : selected->source;

    // 2. 加载并严格校验 <packId>.json（协议版本、坐标版本、KEEP 保护区、目标冲突与依赖无环）。
    const fs::path pack_file = blueprints_dir / (selected->pack_id + ".json");
    auto pack_raw = read_text_file_bounded(pack_file, kMaxBlueprintJsonBytes);
    if (!pack_raw.ok()) {
        return fail_with("pack_file_missing",
                         "蓝图包文件缺失或不可读（" + selected->pack_id + ".json），请重新导入蓝图包");
    }
    auto doc_res = parse_blueprint_document(pack_raw.value);
    if (!doc_res.ok()) {
        return fail_with("invalid_blueprint_json", "蓝图包 JSON 非法：" + doc_res.error);
    }
    const BlueprintDoc& doc = doc_res.value;

    res.blueprint_id = doc.blueprint_id;
    res.revision = doc.revision;
    res.island_type = doc.template_map_key;
    res.coordinate_version = doc.coordinate_version;
    res.target_count = doc.targets.size();
    res.protected_zone_count = doc.protected_zones.size();

    if (doc.schema_version != 1) {
        return fail_with("invalid_blueprint_contract",
                         "不支持的蓝图协议版本 schemaVersion=" + std::to_string(doc.schema_version));
    }
    if (doc.coordinate_version != kCoordinateVersion) {
        return fail_with("invalid_blueprint_contract",
                         "蓝图坐标协议不匹配：期望 world-cell-v1，实际 " + doc.coordinate_version);
    }
    if (doc.default_policy != "KEEP") {
        return fail_with("invalid_blueprint_contract",
                         "蓝图默认策略必须为 KEEP（禁止清场），实际为 " + doc.default_policy);
    }
    if (doc.blueprint_id.empty() || doc.template_map_key.empty() || doc.revision <= 0 ||
        !std::isfinite(doc.meters_per_cell) || doc.meters_per_cell <= 0.0) {
        return fail_with("invalid_blueprint_contract",
                         "蓝图元数据缺失或非法（blueprintId/templateMapKey/revision/metersPerCell）");
    }
    if (doc.scope.empty()) {
        return fail_with("invalid_blueprint_contract", "蓝图作用区 scope 不能为空");
    }
    for (const auto& r : doc.scope) {
        if (!r.has_positive_size()) {
            return fail_with("invalid_blueprint_contract", "蓝图 scope 矩形宽高必须为正整数");
        }
    }
    for (const auto& r : doc.protected_zones) {
        if (!r.has_positive_size()) {
            return fail_with("invalid_blueprint_contract", "蓝图 KEEP 保护区矩形宽高必须为正整数");
        }
    }
    const std::uint64_t protected_area = compute_rect_union_area(doc.protected_zones);
    const std::size_t protected_count_sat =
        (protected_area > static_cast<std::uint64_t>(std::numeric_limits<std::size_t>::max()))
            ? std::numeric_limits<std::size_t>::max()
            : static_cast<std::size_t>(protected_area);
    res.protected_cell_count = protected_count_sat;
    res.progress.keep_protected_cells = protected_count_sat;

    // 校验目标格集合、KEEP 保护区零侵犯、目标重叠冲突及 Kahn 依赖无环。
    std::map<std::string, const TargetDoc*> targets_by_id;
    std::map<WorldCell, std::pair<std::string, TargetSetDoc>, WorldCellLess> claimed_terrain;
    std::map<WorldCell, std::string, WorldCellLess> claimed_object;
    std::set<WorldCell, WorldCellLess> unique_target_cells;
    std::vector<std::string> structural_errors;

    for (const auto& t : doc.targets) {
        if (t.id.empty()) {
            structural_errors.push_back("存在空目标 id");
        } else if (!targets_by_id.emplace(t.id, &t).second) {
            structural_errors.push_back("重复目标 id: " + t.id);
        }
        if (t.kind != "terrain" && t.kind != "object") {
            structural_errors.push_back("目标 " + t.id + " 类型非法: " + t.kind);
        }
        if (t.width <= 0 || t.height <= 0 || t.expanded_cells.empty()) {
            structural_errors.push_back("目标 " + t.id + " 尺寸非法");
            continue;
        }
        if (!t.set.has_declared_property()) {
            structural_errors.push_back("目标 " + t.id + " 未声明任何施工属性");
        }

        for (const auto& cell : t.expanded_cells) {
            unique_target_cells.insert(cell);
            if (!doc.is_in_scope(cell)) {
                res.has_conflicts = true;
                ++res.progress.conflict;
                push_unique_str(res.pause_reasons,
                                "目标 " + t.id + " 超出作用区 scope: (" + std::to_string(cell.gx) + "," +
                                    std::to_string(cell.gz) + ")");
            }
            if (doc.is_in_protected(cell)) {
                res.has_conflicts = true;
                ++res.progress.keep_violations;
                ++res.progress.conflict;
                push_unique_str(res.pause_reasons,
                                "目标 " + t.id + " 触犯 KEEP 保护区: (" + std::to_string(cell.gx) + "," +
                                    std::to_string(cell.gz) + ")");
            }
            if (t.kind == "terrain") {
                auto it = claimed_terrain.find(cell);
                if (it != claimed_terrain.end()) {
                    if (it->second.second.conflicts_with(t.set)) {
                        res.has_conflicts = true;
                        ++res.progress.conflict;
                        push_unique_str(res.pause_reasons,
                                        "地形目标 " + t.id + " 与 " + it->second.first + " 在 (" +
                                            std::to_string(cell.gx) + "," + std::to_string(cell.gz) + ") 属性冲突");
                    } else {
                        it->second.second.merge_from(t.set);
                    }
                } else {
                    claimed_terrain.emplace(cell, std::make_pair(t.id, t.set));
                }
            } else if (t.kind == "object") {
                auto [it, inserted] = claimed_object.emplace(cell, t.id);
                if (!inserted && it->second != t.id) {
                    res.has_conflicts = true;
                    ++res.progress.conflict;
                    push_unique_str(res.pause_reasons,
                                    "物件目标 " + t.id + " 与 " + it->second + " 在 (" +
                                        std::to_string(cell.gx) + "," + std::to_string(cell.gz) + ") 占地冲突");
                }
            }
        }
    }
    res.unique_target_cell_count = unique_target_cells.size();

    if (!structural_errors.empty()) {
        return fail_with("invalid_blueprint_contract", "蓝图目标定义非法：" + structural_errors.front());
    }

    // Kahn 拓扑排序检测自依赖、未知依赖与依赖环。
    std::map<std::string, int> in_degree;
    std::map<std::string, std::vector<std::string>> dependents;
    for (const auto& t : doc.targets) {
        in_degree[t.id] = 0;
        dependents[t.id] = {};
    }
    for (const auto& t : doc.targets) {
        std::set<std::string> seen_deps;
        for (const auto& dep : t.depends_on) {
            if (dep == t.id) {
                res.has_conflicts = true;
                res.execution_paused = true;
                return fail_with("dependency_cycle", "蓝图存在自依赖目标：" + t.id);
            }
            if (targets_by_id.find(dep) == targets_by_id.end()) {
                return fail_with("invalid_blueprint_contract",
                                 "蓝图目标 " + t.id + " 依赖不存在的目标：" + dep);
            }
            if (seen_deps.insert(dep).second) {
                dependents[dep].push_back(t.id);
                ++in_degree[t.id];
            }
        }
    }
    std::deque<std::string> topo_q;
    for (const auto& t : doc.targets) {
        if (in_degree[t.id] == 0) topo_q.push_back(t.id);
    }
    while (!topo_q.empty()) {
        const std::string cur = topo_q.front();
        topo_q.pop_front();
        res.topological_order.push_back(cur);
        for (const auto& nxt : dependents[cur]) {
            if (--in_degree[nxt] == 0) topo_q.push_back(nxt);
        }
    }
    if (res.topological_order.size() < doc.targets.size()) {
        res.has_conflicts = true;
        res.execution_paused = true;
        res.topological_order.clear();
        return fail_with("dependency_cycle", "蓝图目标依赖存在环路，已安全拦截执行");
    }

    // 硬红线：任何 KEEP 保护区侵犯或目标重叠冲突直接拦截，绝不生成施工批次。
    if (res.has_conflicts) {
        res.execution_paused = true;
        res.progress.total_targets = std::max(res.progress.total_targets, res.progress.conflict);
        const std::string code =
            (res.progress.keep_violations > 0u) ? "keep_protection_violation" : "blueprint_conflict";
        const std::string reason = res.pause_reasons.empty()
                                       ? std::string("蓝图校验发现冲突或 KEEP 保护区侵犯，已安全拦截")
                                       : res.pause_reasons.front();
        return fail_with(code, "蓝图安全拦截：" + reason);
    }

    // 3. 只读尝试读取 BPP 快照（严禁写游戏缓存/存档，复用 StrictSnapshotLoader）。
    SnapshotCellIndex snap_index{};
    const fs::path snap_dir = discover_readonly_snapshot_dir(ctx, cfg, overrides_dir);
    if (snap_dir.empty()) {
        res.snapshot_status = "MISSING_WORLD_SNAPSHOT";
        res.warnings.push_back("未检测到对应岛屿只读 BPP 快照，全部目标格诚实标为 UNKNOWN（绝不伪判已完成）");
    } else {
        std::error_code ec;
        const bool has_manifest = fs::is_regular_file(snap_dir / "blueprint_manifest.json", ec);
        if (!has_manifest) {
            res.snapshot_status = "MISSING_MANIFEST_DEGRADED";
            res.warnings.push_back("快照目录缺少 blueprint_manifest.json，按降级只读处理，全部目标标为 UNKNOWN");
        } else {
            SnapshotLoadRequest req{};
            req.root_dir = snap_dir;
            req.expected_account_key = cfg.expected_account_key;
            req.expected_island_instance_id = cfg.expected_island_instance_id;
            req.expected_template_map_key = cfg.verify_island_match ? doc.template_map_key : std::string{};
            req.expected_game_version = cfg.expected_game_version;
            req.expected_coordinate_version = std::string(kCoordinateVersion);
            req.declared_source = SnapshotDataSource::APP_OWNED_SNAPSHOT;
            req.require_manifest = true;
            if (const auto manifest_grid = pre_read_manifest_grid_spec(snap_dir);
                manifest_grid.has_value() && manifest_grid->is_valid() &&
                std::abs(manifest_grid->meters_per_cell - doc.meters_per_cell) <= 1e-9) {
                req.expected_world_grid = *manifest_grid;
            } else {
                req.expected_world_grid.meters_per_cell = doc.meters_per_cell;
            }

            const StrictSnapshotLoader loader{};
            const WorldSnapshot snap = loader.load_snapshot(req);
            res.snapshot_status = std::string(to_string(snap.validity));

            if (cfg.verify_island_match) {
                if (snap.validity == SnapshotValidity::INVALID_MISMATCH ||
                    (!snap.template_map_key.empty() && snap.template_map_key != doc.template_map_key)) {
                    res.has_conflicts = true;
                    res.execution_paused = true;
                    push_unique_str(res.pause_reasons,
                                    "岛屿模板/身份校验失配：蓝图=" + doc.template_map_key + "，快照=" +
                                        (snap.template_map_key.empty() ? std::string("unknown") : snap.template_map_key));
                    return fail_with("island_mismatch", res.pause_reasons.back());
                }
                if (snap.validity == SnapshotValidity::INVALID_CORRUPTED) {
                    res.has_conflicts = true;
                    res.execution_paused = true;
                    push_unique_str(res.pause_reasons, "只读 BPP 快照校验损坏或枚举漂移，已安全拦截");
                    return fail_with("snapshot_corrupted", res.pause_reasons.back());
                }
                if (!cfg.expected_account_key.empty() && !cfg.expected_island_instance_id.empty() &&
                    !cfg.expected_game_version.empty()) {
                    SnapshotExpectation exp{};
                    exp.account_key = cfg.expected_account_key;
                    exp.island_instance_id = cfg.expected_island_instance_id;
                    exp.template_map_key = doc.template_map_key;
                    exp.game_version = cfg.expected_game_version;
                    exp.coordinate_version = std::string(kCoordinateVersion);
                    exp.world_grid = snap.world_grid;
                    const auto gate = StrictSnapshotLoader::evaluate_acceptance_gate(snap, exp);
                    if (!gate.accepted) {
                        res.has_conflicts = true;
                        res.execution_paused = true;
                        push_unique_str(res.pause_reasons, "BPP 快照准入守卫拒绝（身份/网格/跨层校验未通过）");
                        return fail_with("island_mismatch", res.pause_reasons.back());
                    }
                    // 仅尾部 16B 校验变动而无实质几何变更时，禁止误报施工已完成。
                    if (!gate.confirm_construction_completed) {
                        res.execution_paused = true;
                        push_unique_str(res.pause_reasons, "BPP 快照未确认实质几何变更（疑似仅尾部变动），暂停确认完工");
                        return fail_with("construction_unconfirmed", res.pause_reasons.back());
                    }
                }
            }

            snap_index = build_snapshot_cell_index(snap);
            if (!snap_index.valid) {
                res.warnings.push_back("只读 BPP 快照状态为 " + res.snapshot_status +
                                       "，未满足完整核验条件，相关目标诚实保持 UNKNOWN");
            }
        }
    }

    // 4. 结合只读 journal 与只读 BPP 快照计算 8 态统计。
    const auto unconfirmed_journal =
        load_unconfirmed_journal_targets(blueprints_dir, doc.blueprint_id, doc.revision);
    res.has_unconfirmed_journal = !unconfirmed_journal.empty();

    struct TerrainCellEval {
        std::vector<std::string> target_ids;
        TargetSetDoc merged_set;
    };
    std::map<WorldCell, TerrainCellEval, WorldCellLess> terrain_cells;
    for (const auto& t : doc.targets) {
        if (t.kind != "terrain") continue;
        for (const auto& cell : t.expanded_cells) {
            auto& entry = terrain_cells[cell];
            if (std::find(entry.target_ids.begin(), entry.target_ids.end(), t.id) ==
                entry.target_ids.end()) {
                entry.target_ids.push_back(t.id);
            }
            entry.merged_set.merge_from(t.set);
        }
    }

    std::map<std::string, std::vector<WorldCell>> pending_cells_by_target;
    std::set<std::string> target_has_unknown;
    std::set<std::string> target_not_satisfied;

    for (const auto& [cell, eval] : terrain_cells) {
        BlueprintCellState st = classify_terrain_cell(snap_index, cell, eval.merged_set);
        for (const auto& tid : eval.target_ids) {
            if (const auto jit = unconfirmed_journal.find(tid); jit != unconfirmed_journal.end()) {
                st = jit->second;
                break;
            }
        }
        increment_progress(res.progress, st);
        if (st == BlueprintCellState::Pending) {
            for (const auto& tid : eval.target_ids) {
                pending_cells_by_target[tid].push_back(cell);
                target_not_satisfied.insert(tid);
            }
        } else if (st == BlueprintCellState::Unknown) {
            for (const auto& tid : eval.target_ids) {
                target_has_unknown.insert(tid);
                target_not_satisfied.insert(tid);
            }
        } else if (st != BlueprintCellState::AlreadyPresent && st != BlueprintCellState::Verified) {
            for (const auto& tid : eval.target_ids) {
                target_not_satisfied.insert(tid);
            }
        }
    }

    std::set<std::string> pending_object_targets;
    for (const auto& t : doc.targets) {
        if (t.kind != "object") continue;
        BlueprintCellState st = classify_object_target(snap_index, t);
        if (const auto jit = unconfirmed_journal.find(t.id); jit != unconfirmed_journal.end()) {
            st = jit->second;
        }
        increment_progress(res.progress, st);
        if (st == BlueprintCellState::Pending) {
            pending_object_targets.insert(t.id);
            target_not_satisfied.insert(t.id);
        } else if (st == BlueprintCellState::Unknown) {
            target_has_unknown.insert(t.id);
            target_not_satisfied.insert(t.id);
        } else if (st != BlueprintCellState::AlreadyPresent && st != BlueprintCellState::Verified) {
            target_not_satisfied.insert(t.id);
        }
    }

    for (const auto& tid : res.topological_order) {
        if (target_has_unknown.count(tid) > 0u) {
            res.skipped_unknown_target_ids.push_back(tid);
        }
    }

    if (res.has_unconfirmed_journal || res.progress.waiting_sync > 0u) {
        res.execution_paused = true;
        push_unique_str(res.pause_reasons, "存在未确认的在途施工流水（WAITING_SYNC/UNKNOWN），禁止重复提交");
    }
    if (cfg.conflict_policy == BlueprintConflictPolicy::PauseOnAny && res.progress.unknown > 0u) {
        res.execution_paused = true;
        push_unique_str(res.pause_reasons,
                        "策略 pause_on_any 检测到 " + std::to_string(res.progress.unknown) +
                            " 项未知状态（UNKNOWN），已暂停分批排程");
    }
    if (::petit::common::is_debug_log_enabled() && ctx.log) {
        ::petit::common::ProtocolEmitter(ctx.log).emit_level_log(
            ::petit::common::LogLevel::Debug,
            "[BLUEPRINT] diff_done snap=" + res.snapshot_status +
                " pending=" + std::to_string(res.progress.pending) +
                " unknown=" + std::to_string(res.progress.unknown) +
                " paused=" + std::to_string(res.execution_paused ? 1 : 0));
    }

    // 5. 拓扑分批预演：未暂停时按 batch_limit（1..10）切分安全待建批次；未知格绝不编入批次。
    if (!res.execution_paused) {
        PETIT_OP_SPAN(::petit::common::OpCategory::Action, "blueprint_plan");
        std::set<std::string> blocked_or_unknown_targets;
        for (const auto& tid : res.topological_order) {
            const auto* t = targets_by_id[tid];
            bool dep_blocked = false;
            for (const auto& dep : t->depends_on) {
                if (blocked_or_unknown_targets.count(dep) > 0u) {
                    dep_blocked = true;
                    break;
                }
            }
            if (dep_blocked || target_has_unknown.count(tid) > 0u) {
                blocked_or_unknown_targets.insert(tid);
                continue;
            }
            const bool is_pending = (t->kind == "terrain")
                                        ? (pending_cells_by_target.count(tid) > 0u)
                                        : (pending_object_targets.count(tid) > 0u);
            if (!is_pending) {
                if (target_not_satisfied.count(tid) > 0u) {
                    blocked_or_unknown_targets.insert(tid);
                }
                continue;
            }

            std::vector<WorldCell> cells;
            if (t->kind == "terrain") {
                cells = pending_cells_by_target[tid];
            } else {
                cells.push_back(WorldCell{t->gx, t->gz});
            }
            if (cells.empty()) continue;

            const std::size_t limit = static_cast<std::size_t>(cfg.batch_limit);
            if (cells.size() > limit) {
                for (std::size_t off = 0; off < cells.size(); off += limit) {
                    BlueprintPlannedBatch b{};
                    b.batch_index = static_cast<int>(res.planned_batches.size()) + 1;
                    b.target_ids.push_back(tid);
                    const std::size_t end = std::min(off + limit, cells.size());
                    b.cells.insert(b.cells.end(), cells.begin() + static_cast<std::ptrdiff_t>(off),
                                   cells.begin() + static_cast<std::ptrdiff_t>(end));
                    res.planned_batches.push_back(std::move(b));
                }
            } else if (!res.planned_batches.empty() &&
                       res.planned_batches.back().cells.size() + cells.size() <= limit) {
                auto& back = res.planned_batches.back();
                back.target_ids.push_back(tid);
                back.cells.insert(back.cells.end(), cells.begin(), cells.end());
            } else {
                BlueprintPlannedBatch b{};
                b.batch_index = static_cast<int>(res.planned_batches.size()) + 1;
                b.target_ids.push_back(tid);
                b.cells = std::move(cells);
                res.planned_batches.push_back(std::move(b));
            }
        }
    }

    // 5.5 编译多阶段实机施工计划：山体升降（ElevationBuildPlan）-> 水域挖填（WaterBuildPlan）-> 路面铺装（RoadBuildPlan）。
    if (!res.execution_paused) {
        std::set<WorldCell, RoadCellLess> keep_cells;
        for (const auto& pz : doc.protected_zones) {
            for (int dx = 0; dx < pz.width; ++dx) {
                for (int dz = 0; dz < pz.height; ++dz) {
                    int px = 0;
                    int pz_coord = 0;
                    if (checked_add_i32(pz.gx, dx, px) && checked_add_i32(pz.gz, dz, pz_coord)) {
                        keep_cells.insert(WorldCell{px, pz_coord});
                    }
                }
            }
        }

        std::vector<TerrainCellPlanItem> elev_items;
        std::vector<WaterCellPlanItem> water_items;
        std::vector<RoadCellPlanItem> road_items;
        for (const auto& tid : res.topological_order) {
            const auto* t = targets_by_id[tid];
            if (t == nullptr || t->kind != "terrain") continue;
            const auto pit = pending_cells_by_target.find(tid);
            if (pit == pending_cells_by_target.end()) continue;
            for (const WorldCell& wc : pit->second) {
                if (t->set.build_level.has_value()) {
                    TerrainCellPlanItem ei{};
                    ei.cell = wc;
                    ei.target_build_level = *t->set.build_level;
                    ei.target_id = tid;
                    elev_items.push_back(std::move(ei));
                }
                if (t->set.water_present.has_value()) {
                    WaterCellPlanItem wi{};
                    wi.cell = wc;
                    wi.build_level = t->set.build_level.value_or(2);
                    wi.water_present = *t->set.water_present;
                    wi.target_id = tid;
                    water_items.push_back(std::move(wi));
                }
                if (t->set.material_id.has_value()) {
                    RoadCellPlanItem item{};
                    item.cell = wc;
                    item.build_level = t->set.build_level.value_or(1);
                    item.material_id = *t->set.material_id;
                    item.color_id = t->set.color_id.value_or("");
                    item.stamp_id = t->set.stamp_id.value_or("");
                    item.target_id = tid;
                    road_items.push_back(std::move(item));
                }
            }
        }
        if (!elev_items.empty()) {
            ElevationBuildCompileOptions eopts{};
            eopts.fresh_ublk = snap_index.fresh_ublk;
            eopts.protected_cells = keep_cells;
            res.elevation_plan = compile_elevation_build_plan(elev_items, eopts);
            ctx.emit_log("山体高程编译：改造步数 " + std::to_string(res.elevation_plan.planned_cell_steps) +
                         " 格步｜趟次 " + std::to_string(res.elevation_plan.passes.size()) +
                         "｜3×3 笔刷 " + std::to_string(res.elevation_plan.stamp_3x3_count) +
                         " 次｜1×1 笔刷 " + std::to_string(res.elevation_plan.stamp_1x1_count) + " 次");
        }
        if (!water_items.empty()) {
            WaterBuildCompileOptions wopts{};
            wopts.fresh_ublk = snap_index.fresh_ublk;
            wopts.protected_cells = keep_cells;
            res.water_plan = compile_water_build_plan(water_items, wopts);
            ctx.emit_log("河流施工编译：挖河 " + std::to_string(res.water_plan.dig_cell_count) +
                         " 格｜填平 " + std::to_string(res.water_plan.fill_cell_count) +
                         " 格｜3×3 笔刷 " + std::to_string(res.water_plan.stamp_3x3_count) +
                         " 次｜1×1 笔刷 " + std::to_string(res.water_plan.stamp_1x1_count) + " 次");
        }
        if (!road_items.empty()) {
            RoadBuildCompileOptions ropts{};
            ropts.fresh_ublk = snap_index.fresh_ublk;
            ropts.protected_cells = keep_cells;
            res.road_plan = compile_road_build_plan(road_items, ropts);
            ctx.emit_log("铺装连续段编译：待铺 " + std::to_string(res.road_plan.planned_cell_count) +
                         " 格｜3×3 笔刷 " + std::to_string(res.road_plan.stamp_3x3_count) +
                         " 次｜1×1 笔刷 " + std::to_string(res.road_plan.stamp_1x1_count) +
                         " 次｜连续段 " + std::to_string(res.road_plan.runs.size()) +
                         " 段｜切材 " + std::to_string(res.road_plan.material_switch_count) +
                         " 次｜UBLK同材质跳过 " + std::to_string(res.road_plan.skipped_ublk_matched_count) + " 格");
        }
    }

    // 输出完整差异与分批预演摘要（供进度日志可视化审阅）。
    ctx.emit_log("星球蓝图预演：名称=" + res.pack_name +
                 "（pack_id=" + res.pack_id + "，来源=" + res.pack_source +
                 "，岛型=" + res.island_type + "，坐标=" + res.coordinate_version +
                 "，目标=" + std::to_string(res.target_count) + " 项 / " +
                 std::to_string(res.unique_target_cell_count) + " 格，KEEP 保护=" +
                 std::to_string(res.protected_cell_count) + " 格）");
    ctx.emit_log("蓝图 8 态统计（快照=" + res.snapshot_status + "）：总计 " +
                 std::to_string(res.progress.total_targets) +
                 "｜已存在 " + std::to_string(res.progress.already_present) +
                 "｜已核实 " + std::to_string(res.progress.verified) +
                 "｜待建 " + std::to_string(res.progress.pending) +
                 "｜未知 " + std::to_string(res.progress.unknown) +
                 "｜待同步 " + std::to_string(res.progress.waiting_sync) +
                 "｜阻挡 " + std::to_string(res.progress.blocked) +
                 "｜偏位 " + std::to_string(res.progress.misplaced) +
                 "｜冲突 " + std::to_string(res.progress.conflict) +
                 "｜计划批次 " + std::to_string(res.planned_batches.size()) +
                 "（每批上限 " + std::to_string(cfg.batch_limit) + " 格）");
    for (const auto& w : res.warnings) {
        ctx.emit_log("[warn] " + w);
    }

    // 6. 按 execution_mode 执行诚实安全门禁（绝不越过 B1/B3 标定门禁盲目落指）。
    if (res.has_unconfirmed_journal) {
        return fail_with("unconfirmed_journal",
                         "检测到未确认的在途施工流水（WAITING_SYNC/UNKNOWN），已安全暂停（零触控）", true);
    }

    if (cfg.execution_mode == BlueprintExecutionMode::VerifiedBatch) {
        if (!res.calibration_gate.live_write_allowed) {
            if (::petit::common::is_debug_log_enabled() && ctx.log) {
                ::petit::common::ProtocolEmitter(ctx.log).emit_level_log(
                    ::petit::common::LogLevel::Debug,
                    "[BLUEPRINT] calibration_gate_blocked batches=" + std::to_string(res.planned_batches.size()));
            }
            res.calibration_gate_blocked = true;
            return fail_with(std::string(kCalibrationGateBlockedCode),
                             std::string(kCalibrationGateBlockedMessageCn), true);
        }
    }

    res.ok = true;
    res.stop_code = "dry_run_completed";
    res.message = "只读差异分析与分批预演完成（零触控操作）：目标 " + res.pack_name +
                  "，计划批次 " + std::to_string(res.planned_batches.size()) + " 批";
    ctx.emit_log("[ok] " + res.message);
    return res;
}

std::string BlueprintBuildResult::to_summary_json() const {
    JsonValue root = JsonValue::object();
    root.set("ok", ok);
    root.set("zero_touch_guaranteed", zero_touch_guaranteed);
    root.set("stop_code", stop_code);
    root.set("message", message);
    root.set("pack_id", pack_id);
    root.set("pack_name", pack_name);
    root.set("pack_source", pack_source);
    root.set("blueprint_id", blueprint_id);
    root.set("revision", revision);
    root.set("island_type", island_type);
    root.set("coordinate_version", coordinate_version);
    root.set("snapshot_status", snapshot_status);
    root.set("execution_paused", execution_paused);
    root.set("has_conflicts", has_conflicts);
    root.set("calibration_gate_blocked", calibration_gate_blocked);
    auto to_json_i64 = [](std::size_t v) noexcept -> std::int64_t {
        constexpr auto kMaxI64 = static_cast<std::uint64_t>(std::numeric_limits<std::int64_t>::max());
        const auto u = static_cast<std::uint64_t>(v);
        return (u > kMaxI64) ? std::numeric_limits<std::int64_t>::max() : static_cast<std::int64_t>(u);
    };
    root.set("planned_batch_count", to_json_i64(planned_batches.size()));
    if (elevation_plan.planned_cell_steps > 0u || elevation_plan.skipped_already_matched_count > 0u) {
        JsonValue ep = JsonValue::object();
        ep.set("planned_cell_steps", to_json_i64(elevation_plan.planned_cell_steps));
        ep.set("pass_count", to_json_i64(elevation_plan.passes.size()));
        ep.set("stamp_3x3_count", to_json_i64(elevation_plan.stamp_3x3_count));
        ep.set("stamp_1x1_count", to_json_i64(elevation_plan.stamp_1x1_count));
        ep.set("skipped_matched_cells", to_json_i64(elevation_plan.skipped_already_matched_count));
        root.set("elevation_plan", std::move(ep));
    }
    if (water_plan.planned_cell_count > 0u || water_plan.skipped_ublk_matched_count > 0u) {
        JsonValue wp = JsonValue::object();
        wp.set("planned_cells", to_json_i64(water_plan.planned_cell_count));
        wp.set("dig_cells", to_json_i64(water_plan.dig_cell_count));
        wp.set("fill_cells", to_json_i64(water_plan.fill_cell_count));
        wp.set("stamp_3x3_count", to_json_i64(water_plan.stamp_3x3_count));
        wp.set("stamp_1x1_count", to_json_i64(water_plan.stamp_1x1_count));
        wp.set("skipped_ublk_cells", to_json_i64(water_plan.skipped_ublk_matched_count));
        root.set("water_plan", std::move(wp));
    }
    if (road_plan.planned_cell_count > 0u || road_plan.skipped_ublk_matched_count > 0u) {
        JsonValue rp = JsonValue::object();
        rp.set("planned_cells", to_json_i64(road_plan.planned_cell_count));
        rp.set("stamp_3x3_count", to_json_i64(road_plan.stamp_3x3_count));
        rp.set("stamp_1x1_count", to_json_i64(road_plan.stamp_1x1_count));
        rp.set("run_count", to_json_i64(road_plan.runs.size()));
        rp.set("material_switch_count", to_json_i64(road_plan.material_switch_count));
        rp.set("skipped_ublk_cells", to_json_i64(road_plan.skipped_ublk_matched_count));
        root.set("road_plan", std::move(rp));
    }

    JsonValue prog = JsonValue::object();
    prog.set("total_targets", to_json_i64(progress.total_targets));
    prog.set("already_present", to_json_i64(progress.already_present));
    prog.set("verified", to_json_i64(progress.verified));
    prog.set("pending", to_json_i64(progress.pending));
    prog.set("unknown", to_json_i64(progress.unknown));
    prog.set("waiting_sync", to_json_i64(progress.waiting_sync));
    prog.set("blocked", to_json_i64(progress.blocked));
    prog.set("misplaced", to_json_i64(progress.misplaced));
    prog.set("conflict", to_json_i64(progress.conflict));
    prog.set("keep_protected_cells", to_json_i64(progress.keep_protected_cells));
    prog.set("keep_violations", to_json_i64(progress.keep_violations));
    root.set("progress", std::move(prog));
    return root.dump();
}

std::string format_blueprint_build_summary_cn(const BlueprintBuildResult& r) {
    if (r.pack_id.empty()) {
        return "星球蓝图建设：" + (r.message.empty() ? r.stop_code : r.message);
    }
    return "星球蓝图建设[" + r.pack_name + "/" + r.pack_source + "/" + r.island_type + "]：" +
           (r.message.empty() ? r.stop_code : r.message) +
           "（格数 " + std::to_string(r.unique_target_cell_count) +
           "，KEEP " + std::to_string(r.protected_cell_count) +
           "，已满足 " + std::to_string(r.progress.satisfied()) +
           "/待建 " + std::to_string(r.progress.pending) +
           "/未知 " + std::to_string(r.progress.unknown) +
           "/冲突 " + std::to_string(r.progress.conflict) +
           "，批次 " + std::to_string(r.planned_batches.size()) + "）";
}

} // namespace petit::blueprint
