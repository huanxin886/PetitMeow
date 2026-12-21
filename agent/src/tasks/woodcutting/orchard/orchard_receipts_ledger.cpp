#include "orchard_internal.hpp"

#include <algorithm>
#include <atomic>
#include <cmath>
#include <cstddef>
#include <cstdint>
#include <filesystem>
#include <fstream>
#include <map>
#include <optional>
#include <sstream>
#include <string>
#include <string_view>
#include <utility>
#include <vector>

#include "petit/account_uid_reader.hpp"
#include "petit/harvest_toast_ocr.hpp"
#include "petit/json_lite.hpp"

namespace petit::nav {
namespace {

int parse_trailing_quantity(std::string_view text) {
    // 识别 "x2" / "×3" / "+2" / "x 2" 等数量后缀，无后缀返回 1。
    int qty = 1;
    for (std::size_t i = 0; i < text.size(); ++i) {
        const unsigned char ch = static_cast<unsigned char>(text[i]);
        bool marker = (ch == 'x' || ch == 'X' || ch == '+');
        std::size_t next_i = i + 1;
        if (!marker && i + 1 < text.size() &&
            static_cast<unsigned char>(text[i]) == 0xC3 &&
            static_cast<unsigned char>(text[i + 1]) == 0x97) { // UTF-8 '×'
            marker = true;
            next_i = i + 2;
        }
        if (!marker) continue;
        while (next_i < text.size() && text[next_i] == ' ') ++next_i;
        int val = 0;
        int digits = 0;
        while (next_i < text.size() && text[next_i] >= '0' && text[next_i] <= '9' && digits < 3) {
            val = val * 10 + (text[next_i] - '0');
            ++next_i;
            ++digits;
        }
        if (digits > 0 && val > 0) {
            qty = val;
        }
    }
    return qty;
}

} // namespace

// ---------------------------------------------------------------------------
// Wood Receipt Verification & Harvest Log (#568)
// ---------------------------------------------------------------------------

const std::vector<std::string>& orchard_wood_names() {
    static const std::vector<std::string> kNames = {
        "碎木",
        "银杏木",
        "杉木",
        "原木",
        "热木",
        "猴面包木",
        "龙血树木",
        "寒松木",
    };
    return kNames;
}

bool is_orchard_wood_name(std::string_view text) {
    for (const auto& name : orchard_wood_names()) {
        if (text.find(name) != std::string_view::npos) return true;
    }
    return false;
}

std::vector<OrchardWoodRow> parse_wood_toast_rows(const std::vector<OcrHit>& hits, double scale) {
    std::vector<OrchardWoodRow> rows;
    for (const auto& h : hits) {
        if (h.text.empty()) continue;
        // 过滤联机好友拾取 Toast 副行
        const int main_cy = h.box.y + h.box.h / 2;
        if (HarvestToastOcr::has_friend_subline_in_slot(
                hits, h.box.x, main_cy, h.box.h, scale)) {
            continue;
        }
        for (const auto& wood : orchard_wood_names()) {
            if (h.text.find(wood) != std::string::npos) {
                rows.push_back({wood, parse_trailing_quantity(h.text)});
                break;
            }
        }
    }
    return rows;
}

void OrchardReceipts::reset() {
    previous_rows_.clear();
    credited_rows_.clear();
    credited_by_wood_.clear();
    anchor_gray_.clear();
    blank_frames_ = 0;
}

std::vector<std::uint8_t> OrchardReceipts::to_small_gray(const ImageView& roi) {
    if (roi.empty() || roi.channels() < 3) return {};
    constexpr int kSmallW = 32;
    constexpr int kSmallH = 16;
    std::vector<std::uint8_t> out(static_cast<std::size_t>(kSmallW) * static_cast<std::size_t>(kSmallH), 0);
    for (int y = 0; y < kSmallH; ++y) {
        const int sy = std::min(roi.height() - 1, (y * roi.height()) / kSmallH);
        const std::uint8_t* row = roi.row(sy);
        for (int x = 0; x < kSmallW; ++x) {
            const int sx = std::min(roi.width() - 1, (x * roi.width()) / kSmallW);
            const std::uint8_t* px = row + sx * roi.channels();
            const int gray = (px[0] * 114 + px[1] * 587 + px[2] * 299) / 1000;
            out[static_cast<std::size_t>(y) * static_cast<std::size_t>(kSmallW) +
                static_cast<std::size_t>(x)] = static_cast<std::uint8_t>(std::clamp(gray, 0, 255));
        }
    }
    return out;
}

double OrchardReceipts::normalized_cross_correlation(const std::vector<std::uint8_t>& a,
                                                     const std::vector<std::uint8_t>& b) noexcept {
    if (a.empty() || a.size() != b.size()) return 0.0;
    double mean_a = 0.0;
    double mean_b = 0.0;
    const double n = static_cast<double>(a.size());
    for (std::size_t i = 0; i < a.size(); ++i) {
        mean_a += static_cast<double>(a[i]);
        mean_b += static_cast<double>(b[i]);
    }
    mean_a /= n;
    mean_b /= n;
    double num = 0.0;
    double den_a = 0.0;
    double den_b = 0.0;
    for (std::size_t i = 0; i < a.size(); ++i) {
        const double da = static_cast<double>(a[i]) - mean_a;
        const double db = static_cast<double>(b[i]) - mean_b;
        num += da * db;
        den_a += da * da;
        den_b += db * db;
    }
    const double den = std::sqrt(den_a * den_b);
    if (den <= 1e-9) {
        return (den_a <= 1e-9 && den_b <= 1e-9 && std::abs(mean_a - mean_b) < 8.0) ? 1.0 : 0.0;
    }
    return num / den;
}

std::vector<OrchardWoodRow> OrchardReceipts::observe(const std::vector<OrchardWoodRow>& rows,
                                                     const ImageView& toast_roi) {
    std::vector<OrchardWoodRow> added;
    auto cur_gray = to_small_gray(toast_roi);

    // 翻页检测：若 Toast 区域与锚点相关性跌破 0.52，判定旧页已滚走，允许新页同类木材重新入账
    if (!anchor_gray_.empty() && !cur_gray.empty()) {
        const double ncc = normalized_cross_correlation(anchor_gray_, cur_gray);
        if (ncc < kOrchardPageLeftNccThreshold) {
            previous_rows_.clear();
            credited_rows_.clear();
            anchor_gray_.clear();
        }
    }

    if (rows.empty()) {
        ++blank_frames_;
        previous_rows_.clear();
        if (blank_frames_ >= kOrchardReceiptBlankFrames) {
            credited_rows_.clear();
            anchor_gray_.clear();
        }
        return added;
    }

    blank_frames_ = 0;

    // 统计当前帧与上一帧的稳定交集（多重集 min）
    std::map<OrchardWoodRow, int> cur_counts;
    for (const auto& r : rows) ++cur_counts[r];
    std::map<OrchardWoodRow, int> prev_counts;
    for (const auto& r : previous_rows_) ++prev_counts[r];

    for (const auto& [row, cur_n] : cur_counts) {
        auto it_prev = prev_counts.find(row);
        if (it_prev == prev_counts.end()) continue;
        const int stable_n = std::min(cur_n, it_prev->second);
        const int already = credited_rows_[row];
        if (stable_n > already) {
            const int delta = stable_n - already;
            credited_rows_[row] = stable_n;
            credited_by_wood_[row.name] += delta * row.count;
            for (int k = 0; k < delta; ++k) {
                added.push_back(row);
            }
            if (anchor_gray_.empty() && !cur_gray.empty()) {
                anchor_gray_ = cur_gray;
            }
        }
    }

    previous_rows_ = rows;
    return added;
}

bool OrchardReceipts::settled(double elapsed_s) const noexcept {
    return elapsed_s >= kOrchardReceiptSettleS &&
           blank_frames_ >= kOrchardReceiptBlankFrames &&
           anchor_gray_.empty();
}

int OrchardReceipts::total_credited() const noexcept {
    int sum = 0;
    for (const auto& [_, qty] : credited_by_wood_) sum += qty;
    return sum;
}

bool OrchardAttempt::hit() const noexcept {
    if (levels.size() < 2) return false;
    const int drop = levels.front() - levels.back();
    if (drop <= 0 || drop > std::max(1, reserved)) return false;
    for (std::size_t i = 1; i < levels.size(); ++i) {
        if (levels[i] > levels[i - 1]) return false; // 必须单调不增
    }
    return true;
}

bool OrchardAttempt::confirmed() const noexcept {
    return hit() && (direct_wood > 0 || recovered_wood > 0);
}

std::string OrchardAttempt::status() const {
    if (!hit()) return "unconfirmed";
    const int total = total_wood();
    if (total <= 0) return "no_receipt";
    const int expected_drop = levels.front() - levels.back();
    if (total < expected_drop) return "partial";
    return "verified";
}

void OrchardHarvestLog::record(int tree_index,
                               const OrchardAttempt& attempt,
                               const std::map<std::string, int>& wood_delta) {
    records_.push_back({tree_index, attempt.status(), attempt.total_wood()});
    for (const auto& [name, qty] : wood_delta) {
        if (qty > 0) wood_by_species_[name] += qty;
    }
}

OrchardHarvestSummary OrchardHarvestLog::summary() const {
    OrchardHarvestSummary s;
    s.wood_by_species = wood_by_species_;
    for (const auto& r : records_) {
        s.total_wood += r.wood;
        if (r.status == "verified") ++s.verified;
        else if (r.status == "partial") ++s.partial;
        else if (r.status == "no_receipt") ++s.no_receipt;
        else ++s.unconfirmed;
    }
    return s;
}

// ---------------------------------------------------------------------------
// OrchardLedger (Daily Account-Scoped, Zero-PII)
// ---------------------------------------------------------------------------

std::string OrchardLedger::make_tree_key(const OrchardPoint& p) {
    return std::to_string(static_cast<int>(std::llround(p.x))) + "," +
           std::to_string(static_cast<int>(std::llround(p.y)));
}

std::optional<OrchardPoint> OrchardLedger::parse_tree_key(std::string_view key) {
    int x = 0, y = 0;
    if (!orchard_detail::parse_int_pair(key, x, y)) return std::nullopt;
    return OrchardPoint{static_cast<double>(x), static_cast<double>(y)};
}

std::string OrchardLedger::sanitize_account_hash(std::string_view raw_hash) {
    // 严格零 PII 白名单：仅允许 "default" 或标准 21 字符 "acct_<16小写hex>"。
    if (raw_hash.empty() || raw_hash == "unrecognized" || raw_hash == "default") {
        return "default";
    }
    if (raw_hash.size() == 21 && raw_hash.rfind("acct_", 0) == 0) {
        bool valid_hex = true;
        for (std::size_t i = 5; i < 21; ++i) {
            if (!orchard_detail::is_lower_hex(raw_hash[i])) {
                valid_hex = false;
                break;
            }
        }
        if (valid_hex) return std::string(raw_hash);
    }
    if (AccountUidReader::is_valid_game_uid(raw_hash)) {
        // 安全兜底：绝不将明文 UID 写入文件名或 JSON，强制即时 SHA-256 脱敏
        return "acct_" + AccountUidReader::sha256_hex(raw_hash).substr(0, 16);
    }
    return "default";
}

std::filesystem::path OrchardLedger::ledger_file_path(const std::filesystem::path& dir,
                                                      std::string_view account_hash) {
    return dir / ("daily-" + sanitize_account_hash(account_hash) + ".json");
}

std::optional<std::string> OrchardLedger::find_matching_key(const OrchardPoint& p,
                                                            double radius) const {
    double best_d = radius;
    std::optional<std::string> best_key;
    auto scan = [&](const auto& m) {
        for (const auto& [k, _] : m) {
            const auto pt = parse_tree_key(k);
            if (!pt.has_value()) continue;
            const double d = p.dist(*pt);
            if (d < best_d) {
                best_d = d;
                best_key = k;
            }
        }
    };
    scan(trees);
    scan(returns);
    scan(results);
    return best_key;
}

int OrchardLedger::reserve_tree(const OrchardPoint& p, int default_hits) {
    const int clamped_default = std::clamp(default_hits, 1, 3);
    if (const auto existing = find_matching_key(p)) {
        auto it = trees.find(*existing);
        if (it != trees.end()) return std::clamp(it->second, 0, 3);
        trees[*existing] = clamped_default;
        return clamped_default;
    }
    const std::string key = make_tree_key(p);
    trees[key] = clamped_default;
    return clamped_default;
}

void OrchardLedger::set_return(const OrchardPoint& p, std::string_view token, int side) {
    const std::string key = find_matching_key(p).value_or(make_tree_key(p));
    returns[key] = {std::string(token), side};
}

void OrchardLedger::mark_return_checked(const OrchardPoint& p) {
    if (const auto key = find_matching_key(p)) {
        auto it = returns.find(*key);
        if (it != returns.end()) it->second.side = 0;
    }
}

void OrchardLedger::record_result(const OrchardPoint& p,
                                  std::string_view token,
                                  std::string_view status,
                                  int wood,
                                  int hits_consumed) {
    const std::string key = find_matching_key(p).value_or(make_tree_key(p));
    results[key] = {std::string(token), std::string(status), std::max(0, wood)};
    if ((status == "verified" || status == "partial") && hits_consumed > 0) {
        auto it = trees.find(key);
        if (it != trees.end()) {
            it->second = std::max(0, it->second - hits_consumed);
        } else {
            trees[key] = 0;
        }
    }
}

bool OrchardLedger::load_from_file(const std::filesystem::path& path,
                                   std::string_view expected_day_key) {
    trees.clear();
    returns.clear();
    results.clear();
    day_key = std::string(expected_day_key);

    std::ifstream ifs(path);
    if (!ifs.is_open()) return false;
    std::ostringstream oss;
    oss << ifs.rdbuf();
    auto parsed = parse_json(oss.str());
    if (!parsed.ok() || !parsed.value.is_object()) return false;

    const auto& root = parsed.value;
    const auto* day_f = root.find("day_key");
    if (!day_f || !day_f->is_string() || day_f->as_string() != expected_day_key) {
        // 跨日自动清零旧账本
        return false;
    }
    if (const auto* acct_f = root.find("account_hash"); acct_f && acct_f->is_string()) {
        account_hash = sanitize_account_hash(acct_f->as_string());
    }
    if (const auto* trees_f = root.find("trees"); trees_f && trees_f->is_object()) {
        for (const auto& [k, v] : trees_f->as_object()) {
            if (v.is_number()) trees[k] = std::clamp(v.as_int(0), 0, 3);
        }
    }
    if (const auto* ret_f = root.find("returns"); ret_f && ret_f->is_object()) {
        for (const auto& [k, v] : ret_f->as_object()) {
            if (v.is_array() && v.as_array().size() >= 2) {
                returns[k] = {v.as_array()[0].as_string_or(""), v.as_array()[1].as_int(0)};
            }
        }
    }
    if (const auto* res_f = root.find("results"); res_f && res_f->is_object()) {
        for (const auto& [k, v] : res_f->as_object()) {
            if (v.is_array() && v.as_array().size() >= 3) {
                results[k] = {v.as_array()[0].as_string_or(""),
                              v.as_array()[1].as_string_or(""),
                              v.as_array()[2].as_int(0)};
            }
        }
    }
    return true;
}

bool OrchardLedger::save_to_file(const std::filesystem::path& path) const {
    std::error_code ec;
    if (path.has_parent_path()) {
        std::filesystem::create_directories(path.parent_path(), ec);
    }

    JsonValue root = JsonValue::object();
    root.set("day_key", day_key);
    root.set("account_hash", sanitize_account_hash(account_hash));

    JsonValue trees_obj = JsonValue::object();
    for (const auto& [k, v] : trees) trees_obj.set(k, v);
    root.set("trees", std::move(trees_obj));

    JsonValue ret_obj = JsonValue::object();
    for (const auto& [k, v] : returns) {
        JsonValue arr = JsonValue::array();
        arr.push_back(v.token);
        arr.push_back(v.side);
        ret_obj.set(k, std::move(arr));
    }
    root.set("returns", std::move(ret_obj));

    JsonValue res_obj = JsonValue::object();
    for (const auto& [k, v] : results) {
        JsonValue arr = JsonValue::array();
        arr.push_back(v.token);
        arr.push_back(v.status);
        arr.push_back(v.wood);
        res_obj.set(k, std::move(arr));
    }
    root.set("results", std::move(res_obj));

    static std::atomic<std::uint64_t> tmp_seq{0};
    const auto tmp_path =
        path.string() + "." + std::to_string(tmp_seq.fetch_add(1, std::memory_order_relaxed)) + ".tmp";
    {
        std::ofstream ofs(tmp_path, std::ios::binary | std::ios::trunc);
        if (!ofs.is_open()) return false;
        ofs << root.dump();
        ofs.flush();
        if (!ofs.good()) return false;
    }
    std::filesystem::rename(tmp_path, path, ec);
    if (ec) {
        // Windows rename onto existing file fallback
        std::filesystem::remove(path, ec);
        ec.clear();
        std::filesystem::rename(tmp_path, path, ec);
    }
    return !ec;
}

} // namespace petit::nav
