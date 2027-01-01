#include "petit/craft_queue.hpp"

#include <algorithm>
#include <cmath>
#include <cstdint>
#include <map>
#include <optional>
#include <set>
#include <string>
#include <string_view>
#include <utility>
#include <vector>

#include "petit/account_uid_reader.hpp"
#include "petit/common/text/ascii_str.hpp"
#include "petit/json_lite.hpp"
#include "../task_internal.hpp"

namespace petit {
namespace {

constexpr std::string_view kAllTabName = "全部";
constexpr double kStableListDelta = 1.2;
constexpr int kDragGapDefaultX = 787;
constexpr int kDragNearPx = 260;
constexpr int kDragFarPx = 420;
constexpr int kDragFromY = 570;
constexpr int kDragDurationMs = 380;
constexpr double kSkipWaitS = 0.40;
constexpr double kResemblesThreshold = 0.60;

double char_overlap_similarity(std::string_view a, std::string_view b) {
    if (a.empty() || b.empty()) return 0.0;
    auto split_chars = [](std::string_view s) {
        std::vector<std::string> out;
        for (std::size_t i = 0; i < s.size();) {
            const unsigned char c = static_cast<unsigned char>(s[i]);
            std::size_t len = ((c & 0xE0u) == 0xC0u) ? 2u : ((c & 0xF0u) == 0xE0u) ? 3u : ((c & 0xF8u) == 0xF0u) ? 4u : 1u;
            len = std::min(len, s.size() - i);
            out.emplace_back(s.substr(i, len));
            i += len;
        }
        return out;
    };
    const auto ca = split_chars(a);
    const auto cb = split_chars(b);
    std::map<std::string, int> freq;
    for (const auto& ch : cb) ++freq[ch];
    int matched = 0;
    for (const auto& ch : ca) {
        if (auto it = freq.find(ch); it != freq.end() && it->second > 0) {
            --it->second;
            ++matched;
        }
    }
    return (2.0 * static_cast<double>(matched)) / static_cast<double>(ca.size() + cb.size());
}

std::string resolve_account_key_safe(TaskContext& ctx, const ImageView& frame, std::string_view configured) {
    const std::string trimmed = common::trim_ascii(configured);
    if (!trimmed.empty()) return trimmed;
    if (ctx.ocr != nullptr && ctx.mapper != nullptr && !frame.empty()) {
        const auto salt_path = AccountUidReader::resolve_salt_path(ctx.debug_root);
        if (!salt_path.empty()) {
            const std::string salt = AccountUidReader::load_or_create_local_salt(salt_path);
            if (!salt.empty()) {
                const auto det = AccountUidReader::detect_account_hash(ctx, frame, salt);
                if (det.recognized && !det.account_hash.empty() && det.account_hash != "unrecognized") {
                    return det.account_hash;
                }
            }
        }
    }
    return {};
}

class CraftQueueRunner {
public:
    CraftQueueRunner(TaskContext& ctx,
                     const CraftQueueConfig& cfg,
                     const CraftQueueCatalog& catalog,
                     const CookingDetector* cooking,
                     CraftQueueResult& res)
        : ctx_(ctx), cfg_(cfg), catalog_(catalog), cooking_(cooking), res_(res) {}

    void run() {
        if (!ensure_list_ready()) return;

        for (auto& order : res_.queue) {
            if (ctx_.should_stop()) {
                res_.stopped = true;
                res_.stop_reason = "stopped";
                break;
            }
            if (!process_order(order) && (res_.halted_unknown || res_.stopped)) {
                break;
            }
        }

        if (!res_.halted_unknown && !res_.stopped && res_.stop_reason.empty()) {
            res_.ok = true;
            int done_cnt = 0;
            for (const auto& o : res_.queue) {
                if (o.state == "done") ++done_cnt;
            }
            const int rest = static_cast<int>(res_.queue.size()) - done_cnt;
            res_.message = "家具制作结束：共做了 " + std::to_string(res_.total_made) + " 件，" +
                           std::to_string(done_cnt) + " 种全部做完" +
                           (rest > 0 ? ("，" + std::to_string(rest) + " 种没做完。") : "。");
        }
        if (!res_.halted_unknown) {
            emit_sync_metric(/*finished=*/true);
        }
    }

private:
    bool matches_kinds(CraftPageKind kind, std::initializer_list<CraftPageKind> kinds) const noexcept {
        if (kinds.size() == 0u) return kind != CraftPageKind::None;
        for (CraftPageKind k : kinds) {
            if (kind == k) return true;
        }
        return false;
    }

    // 双帧稳定读页：要求连续 2 帧解析出完全一致的目标工作台页面。
    std::optional<std::pair<Image, CraftPageSnapshot>> find_page(
        std::initializer_list<CraftPageKind> kinds, int tries) {
        std::optional<CraftPageSnapshot> last;
        for (int i = 0; i < tries && !ctx_.should_stop(); ++i) {
            auto cap = ctx_.frames->capture();
            if (cap.ok() && !cap.value.empty()) {
                CraftPageSnapshot page = parse_craft_page(ctx_, cap.value.view(), catalog_);
                if (matches_kinds(page.kind, kinds)) {
                    if (last.has_value() && same_craft_page(page, *last)) {
                        return std::make_pair(std::move(cap.value), std::move(page));
                    }
                    last = std::move(page);
                } else {
                    last = std::nullopt;
                }
            } else {
                last = std::nullopt;
            }
            if (ctx_.clock != nullptr && cfg_.settle_wait_s > 0.0 && i + 1 < tries) ctx_.clock->sleep_s(cfg_.settle_wait_s);
        }
        return std::nullopt;
    }

    void settle_list() {
        auto before = ctx_.frames->capture();
        if (!before.ok() || before.value.empty()) return;
        for (int i = 0; i < 16 && !ctx_.should_stop(); ++i) {
            if (ctx_.clock != nullptr && cfg_.settle_wait_s > 0.0) ctx_.clock->sleep_s(cfg_.settle_wait_s);
            auto next = ctx_.frames->capture();
            if (!next.ok() || next.value.empty()) return;
            if (craft_list_frame_diff(before.value.view(), next.value.view()) < kStableListDelta) return;
            before = std::move(next);
        }
    }

    void see_list(Image frame, CraftListPage list_page) {
        cur_frame_ = std::move(frame);
        cur_list_ = std::move(list_page);
        has_list_ = true;
        for (const auto& u : cur_list_.unread) unread_seen_.insert(u);
        for (const auto& c : cur_list_.cards) {
            if (c.crafted) crafted_seen_.insert(c.name);
            if (c.carried) carried_seen_.insert(c.name);
        }
        if (cur_list_.cards.empty()) return;

        double min_y = cur_list_.cards.front().y;
        for (const auto& c : cur_list_.cards) min_y = std::min(min_y, c.y);
        std::map<std::string, int> local;
        for (const auto& c : cur_list_.cards) {
            local[c.name] = static_cast<int>(std::lround((c.y - min_y) / kCraftQueueRowPitch));
        }
        std::set<int> shifts;
        for (const auto& [name, row] : local) {
            if (const auto it = known_rows_.find(name); it != known_rows_.end()) shifts.insert(it->second - row);
        }
        int shift = 0;
        if (shifts.size() != 1u) {
            if (!known_rows_.empty()) forget_rows();
        } else {
            shift = *shifts.begin();
        }
        for (const auto& [name, row] : local) known_rows_[name] = row + shift;
    }

    void forget_rows() {
        known_rows_.clear();
        reached_top_ = false;
        reached_bottom_ = false;
    }

    bool click_and_return_to_list(Point pt) {
        (void)ctx_.touch->click(pt.x, pt.y);
        if (ctx_.clock != nullptr && cfg_.post_click_wait_s > 0.0) ctx_.clock->sleep_s(cfg_.post_click_wait_s);
        auto back = find_page({CraftPageKind::List}, std::max(cfg_.find_page_tries, 20));
        if (!back.has_value()) return false;
        see_list(std::move(back->first), std::move(back->second.list));
        return true;
    }

    bool leave_detail(const Image& frame) {
        return click_and_return_to_list({std::max(0, frame.width() - kCraftQueueCloseFromRight), kCraftQueueCloseY});
    }

    bool ensure_list_ready() {
        auto found = find_page({CraftPageKind::List, CraftPageKind::Detail, CraftPageKind::Result}, cfg_.find_page_tries);
        if (!found.has_value()) {
            res_.stop_reason = "craft_table_not_found";
            res_.message = "没有看到手工图桌。请先走到手工图桌前选「制作」，打开家具列表，再开始。";
            detail::emit_warn(ctx_, res_.message);
            return false;
        }
        res_.account_key = resolve_account_key_safe(ctx_, found->first.view(), cfg_.account_key);

        if (found->second.kind == CraftPageKind::Result) {
            if (!click_and_return_to_list(found->second.result.more_center)) {
                res_.stop_reason = "list_return_failed";
                res_.message = "点击「继续制作」后未能返回手工图桌列表。";
                return false;
            }
        } else if (found->second.kind == CraftPageKind::Detail) {
            if (!leave_detail(found->first)) {
                res_.stop_reason = "list_return_failed";
                res_.message = "从家具详情页返回手工图桌列表失败。";
                return false;
            }
        } else {
            see_list(std::move(found->first), std::move(found->second.list));
        }

        for (int tries = 0; tries < 3 && cur_list_.tab != kAllTabName && !ctx_.should_stop(); ++tries) {
            (void)ctx_.touch->click(cur_frame_.width() / 2 + kCraftQueueAllTabDx, kCraftQueueAllTabY);
            if (ctx_.clock != nullptr && cfg_.post_click_wait_s > 0.0) ctx_.clock->sleep_s(cfg_.post_click_wait_s);
            settle_list();
            auto switched = find_page({CraftPageKind::List}, cfg_.find_page_tries);
            if (!switched.has_value()) break;
            see_list(std::move(switched->first), std::move(switched->second.list));
        }
        if (cur_list_.tab != kAllTabName) {
            res_.stop_reason = "switch_all_tab_failed";
            res_.message = "没有切换到手工图桌的「全部」，请手动切换后重试。";
            return false;
        }
        if (cur_list_.cards.empty()) {
            res_.stop_reason = "empty_list";
            res_.message = "列表里没有读到家具名字。请关闭筛选并确认简体中文后重试。";
            return false;
        }
        return true;
    }

    bool turn_page(bool upward, bool far) {
        std::vector<int> cols;
        for (const auto& c : cur_list_.cards) cols.push_back(static_cast<int>(std::lround(c.x)));
        std::sort(cols.begin(), cols.end());
        cols.erase(std::unique(cols.begin(), cols.end()), cols.end());

        int drag_x = kDragGapDefaultX;
        double best = 1e9;
        for (std::size_t i = 0; i + 1 < cols.size(); ++i) {
            const int diff = cols[i + 1] - cols[i];
            if (diff > 150 && diff < 220) {
                const int gap = (cols[i] + cols[i + 1]) / 2;
                if (std::abs(gap - kDragGapDefaultX) < best) {
                    best = std::abs(gap - kDragGapDefaultX);
                    drag_x = gap;
                }
            }
        }
        const int len = far ? kDragFarPx : kDragNearPx;
        const int y0 = upward ? (kDragFromY - len) : kDragFromY;
        const int y1 = upward ? kDragFromY : (kDragFromY - len);

        std::map<std::string, double> old_ys;
        for (const auto& c : cur_list_.cards) old_ys[c.name] = c.y;
        if (!ctx_.touch->swipe(drag_x, y0, drag_x, y1, kDragDurationMs)) return false;
        settle_list();
        auto next = find_page({CraftPageKind::List}, cfg_.find_page_tries);
        if (!next.has_value()) {
            has_list_ = false;
            return false;
        }
        see_list(std::move(next->first), std::move(next->second.list));
        for (const auto& c : cur_list_.cards) {
            if (const auto it = old_ys.find(c.name); it != old_ys.end() && std::abs(it->second - c.y) < 5.0) {
                return false;
            }
        }
        return true;
    }

    // 0=未找到（已扫全表）, 1=找到且在当前画面, -1=异常中断
    int find_in_list(std::string_view target_name) {
        int still = 0;
        const int max_drags = std::clamp(cfg_.max_drags, 1, 500);
        const int end_rep = std::clamp(cfg_.end_repeats, 1, 6);
        for (int step = 0; step < max_drags && !ctx_.should_stop(); ++step) {
            if (!has_list_) return -1;
            if (cur_list_.find_card(target_name) != nullptr) return 1;
            std::vector<int> shown;
            for (const auto& c : cur_list_.cards) {
                if (const auto it = known_rows_.find(c.name); it != known_rows_.end()) shown.push_back(it->second);
            }
            if (shown.empty()) return -1;
            const int min_s = *std::min_element(shown.begin(), shown.end());
            const int max_s = *std::max_element(shown.begin(), shown.end());

            std::optional<bool> upward;
            if (const auto it = known_rows_.find(std::string(target_name)); it != known_rows_.end()) {
                upward = (static_cast<double>(it->second) < 0.5 * static_cast<double>(min_s + max_s));
            } else if (!reached_bottom_) {
                upward = false;
            } else if (!reached_top_) {
                upward = true;
            } else {
                return 0;
            }

            int target_row = known_rows_.begin()->second;
            if (const auto it = known_rows_.find(std::string(target_name)); it != known_rows_.end()) {
                target_row = it->second;
            } else {
                for (const auto& [k, r] : known_rows_) {
                    (void)k;
                    target_row = *upward ? std::min(target_row, r) : std::max(target_row, r);
                }
            }
            const bool far = (*upward ? (min_s - target_row) : (target_row - max_s)) > kCraftQueueFarRows;
            if (turn_page(*upward, far)) {
                still = 0;
                continue;
            }
            if (!has_list_) return -1;
            if (++still >= end_rep) {
                still = 0;
                if (known_rows_.find(std::string(target_name)) != known_rows_.end()) {
                    forget_rows();
                    see_list(cur_frame_.clone(), cur_list_);
                } else if (*upward) {
                    reached_top_ = true;
                } else {
                    reached_bottom_ = true;
                }
            }
        }
        return -1;
    }

    std::optional<std::string> find_resembling_unread(std::string_view name) const {
        double best = 0.0;
        std::string best_txt;
        for (const auto& u : unread_seen_) {
            const double sim = char_overlap_similarity(u, name);
            if (sim > best) {
                best = sim;
                best_txt = u;
            }
        }
        return (best >= kResemblesThreshold && !best_txt.empty()) ? std::optional<std::string>(best_txt) : std::nullopt;
    }

    // 严禁拖动滑块：仅用 − / + 步进点击，每批后双帧复核。
    std::optional<int> set_count_stepped(const CraftDetailPage& detail, int target) {
        auto count = read_clear_craft_count(
            ctx_, detail, catalog_, cfg_.stepper_offsets, kCraftQueueCountLooks, cfg_.count_look_wait_s);
        int idle = 0;
        for (int run = 0; run < kCraftQueueCountRuns && !ctx_.should_stop(); ++run) {
            if (!count.has_value() || *count == target || idle >= 2) break;
            const bool inc = (target > *count);
            const Point btn{
                detail.confirm_center.x + (inc ? cfg_.stepper_offsets.plus_dx : cfg_.stepper_offsets.minus_dx),
                detail.confirm_center.y + (inc ? cfg_.stepper_offsets.plus_dy : cfg_.stepper_offsets.minus_dy),
            };
            const int clicks = std::min(kCraftQueueCountRun, std::abs(target - *count));
            for (int k = 0; k < clicks && !ctx_.should_stop(); ++k) {
                (void)ctx_.touch->click(btn.x, btn.y);
                if (ctx_.clock != nullptr && cfg_.step_click_wait_s > 0.0) ctx_.clock->sleep_s(cfg_.step_click_wait_s);
            }
            if (ctx_.should_stop()) return std::nullopt;
            const int before = *count;
            count = read_clear_craft_count(
                ctx_, detail, catalog_, cfg_.stepper_offsets, kCraftQueueCountLooks, cfg_.count_look_wait_s);
            idle = (count.has_value() && *count == before) ? (idle + 1) : 0;
        }
        return count;
    }

    bool try_skip_cutscene(const ImageView& frame_bgr) {
        if (cooking_ == nullptr || !cooking_->has_any_template() || ctx_.mapper == nullptr) return false;
        const auto hit = cooking_->detect_skip(frame_bgr, *ctx_.mapper);
        if (!hit.has_value()) return false;
        (void)ctx_.touch->click(hit->click_pt.x, hit->click_pt.y);
        ++res_.skips;
        if (ctx_.clock != nullptr) ctx_.clock->sleep_s(kSkipWaitS);
        return true;
    }

    // 关键双帧结果守卫：跳过过场动画并严格要求连续 2 帧一致的 (name, count)，绝不重按确认制作。
    std::optional<CraftResultPage> await_confirmed_result() {
        const double began = (ctx_.clock != nullptr) ? ctx_.clock->now_s() : 0.0;
        bool left_detail = false;
        std::optional<CraftResultPage> last_res;
        while (!ctx_.should_stop()) {
            const double waited = ((ctx_.clock != nullptr) ? ctx_.clock->now_s() : began) - began;
            if (waited >= cfg_.result_timeout_s) break;
            auto cap = ctx_.frames->capture();
            if (!cap.ok() || cap.value.empty()) {
                last_res = std::nullopt;
                if (ctx_.clock != nullptr && cfg_.settle_wait_s > 0.0) ctx_.clock->sleep_s(cfg_.settle_wait_s);
                continue;
            }
            if (try_skip_cutscene(cap.value.view())) {
                left_detail = true;
                last_res = std::nullopt;
                continue;
            }
            const CraftPageSnapshot page = parse_craft_page(ctx_, cap.value.view(), catalog_);
            if (page.kind == CraftPageKind::Result) {
                if (last_res.has_value() && page.result.name.has_value() && page.result.count.has_value() &&
                    last_res->name == page.result.name && last_res->count == page.result.count) {
                    return page.result;
                }
                last_res = page.result;
                left_detail = true;
            } else {
                last_res = std::nullopt;
                if (page.kind == CraftPageKind::Detail && !left_detail && waited > cfg_.no_answer_s) break;
            }
            if (ctx_.clock != nullptr && cfg_.settle_wait_s > 0.0) ctx_.clock->sleep_s(cfg_.settle_wait_s);
        }
        return std::nullopt;
    }

    void halt_queue_unknown(CraftOrder& order, std::string reason) {
        order.state = "unknown";
        res_.halted_unknown = true;
        res_.ok = false;
        res_.stop_reason = "craft_result_unknown";
        res_.message = std::move(reason);
        detail::emit_err(ctx_, res_.message);
        emit_sync_metric(/*finished=*/true);
    }

    bool process_order(CraftOrder& order) {
        order.state = "working";
        while (order.left() > 0 && !ctx_.should_stop()) {
            const int found_rc = find_in_list(order.name);
            if (found_rc == 0) {
                order.state = "missing";
                std::string msg = "「" + order.name + "」在列表中未找到";
                if (auto alike = find_resembling_unread(order.name); alike.has_value()) {
                    msg += "（可能是读成了「" + *alike + "」）";
                }
                detail::emit_warn(ctx_, msg);
                return true;
            }
            if (found_rc < 0) {
                order.state = "failed";
                res_.stop_reason = "list_lost";
                res_.message = "查找「" + order.name + "」时手工图桌列表异常中断。";
                return false;
            }
            const CraftCard* card = cur_list_.find_card(order.name);
            if (card == nullptr) {
                order.state = "failed";
                return false;
            }

            const double cy = card->y - kCraftQueueCardAbove;
            has_list_ = false;
            (void)ctx_.touch->click(static_cast<int>(std::lround(card->x)),
                                    static_cast<int>(std::lround((cy > kCraftQueueListTop + 10) ? cy : card->y)));
            if (ctx_.clock != nullptr && cfg_.post_click_wait_s > 0.0) ctx_.clock->sleep_s(cfg_.post_click_wait_s);

            auto det_pair = find_page({CraftPageKind::Detail}, std::max(cfg_.find_page_tries, 16));
            if (!det_pair.has_value()) {
                order.state = "failed";
                res_.stop_reason = "detail_open_failed";
                res_.message = "「" + order.name + "」的详情没有打开或未读清。";
                return false;
            }
            const CraftDetailPage detail = det_pair->second.detail;
            if (detail.name != order.name) {
                (void)leave_detail(det_pair->first);
                order.state = "failed";
                res_.stop_reason = "detail_name_mismatch";
                res_.message = "点开的是「" + detail.name + "」，不是「" + order.name + "」，未制作。";
                detail::emit_err(ctx_, res_.message);
                return false;
            }

            const int target = std::min({order.left(), kCraftQueueMaxCount, detail.limit()});
            if (target < 1) {
                (void)leave_detail(det_pair->first);
                order.lacking = compute_craft_lacking(detail.materials, 0, order.left());
                order.state = order.lacking.empty() ? "failed" : "short";
                emit_sync_metric(/*finished=*/false);
                return true;
            }

            const auto count = set_count_stepped(detail, target);
            if (!count.has_value() || *count < 1 || *count > target) {
                if (auto back_det = find_page({CraftPageKind::Detail}, 4); back_det.has_value()) {
                    (void)leave_detail(back_det->first);
                }
                order.state = "failed";
                res_.stop_reason = "count_unread";
                res_.message = "「" + order.name + "」的制作数量未读清或越界，已拒绝点击「确认制作」。";
                detail::emit_err(ctx_, res_.message);
                return false;
            }

            ++res_.confirm_clicks;
            if (!ctx_.touch->click(detail.confirm_center.x, detail.confirm_center.y)) {
                order.state = "failed";
                res_.stop_reason = "confirm_click_failed";
                res_.message = "点击「确认制作」失败，未制作。";
                return false;
            }
            if (ctx_.clock != nullptr && cfg_.post_click_wait_s > 0.0) ctx_.clock->sleep_s(cfg_.post_click_wait_s);

            const auto result_opt = await_confirmed_result();
            if (ctx_.should_stop()) {
                res_.stopped = true;
                halt_queue_unknown(order, "「" + order.name + "」在等待制作结果期间被停止，不确定是否已制作。");
                return false;
            }
            if (!result_opt.has_value() || !result_opt->name.has_value() || !result_opt->count.has_value()) {
                halt_queue_unknown(order, "「" + order.name + "」点了确认制作但结果未读清，已立即停止全部队列以防重复制作。");
                return false;
            }
            if (*result_opt->name != detail.name || *result_opt->count != *count) {
                halt_queue_unknown(order,
                                   "「" + detail.name + "」选了 " + std::to_string(*count) + " 件，结果却读到「" +
                                       *result_opt->name + " ×" + std::to_string(*result_opt->count) +
                                       "」，已立即停止全部队列以防重复制作。");
                return false;
            }

            const int batch_made = *count;
            order.made += batch_made;
            res_.total_made += batch_made;
            if (!click_and_return_to_list(result_opt->more_center)) {
                order.state = (order.left() == 0) ? "done" : "failed";
                res_.stop_reason = "return_to_list_failed";
                res_.message = "制作完成后未能回到手工图桌列表。";
                return false;
            }
            emit_sync_metric(/*finished=*/false);

            if (order.left() > 0 && !has_materials_for_one_more(detail.materials, batch_made)) {
                order.lacking = compute_craft_lacking(detail.materials, batch_made, order.left());
                order.state = order.lacking.empty() ? "failed" : "short";
                emit_sync_metric(/*finished=*/false);
                return true;
            }
        }
        if (order.left() == 0) order.state = "done";
        else if (ctx_.should_stop()) {
            res_.stopped = true;
            res_.stop_reason = "stopped";
        }
        return true;
    }

    void emit_sync_metric(bool finished) {
        res_.crafted.assign(crafted_seen_.begin(), crafted_seen_.end());
        res_.carried.assign(carried_seen_.begin(), carried_seen_.end());
        detail::emit_metric_json(ctx_, build_craft_queue_sync_metric_json(res_, finished));
    }

    TaskContext& ctx_;
    const CraftQueueConfig& cfg_;
    const CraftQueueCatalog& catalog_;
    const CookingDetector* cooking_ = nullptr;
    CraftQueueResult& res_;

    Image cur_frame_;
    CraftListPage cur_list_;
    bool has_list_ = false;
    std::map<std::string, int> known_rows_;
    bool reached_top_ = false;
    bool reached_bottom_ = false;
    std::set<std::string> unread_seen_;
    std::set<std::string> crafted_seen_;
    std::set<std::string> carried_seen_;
};

} // namespace

CraftQueueConfig CraftQueueConfig::from_json(std::string_view json_text) {
    CraftQueueConfig cfg{};
    const auto parsed = ::petit::parse_json(json_text.empty() ? std::string_view("{}") : json_text);
    if (!parsed.ok() || !parsed.value.is_object()) {
        cfg.plan_error = "家具制作参数 JSON 解析失败";
        return cfg;
    }
    const auto& o = parsed.value;
    std::string nested_account_key;
    // 兼容 UI 经由 CraftQueue_PlanJson 下发的 plan_json 字符串（支持完整对象或原始队列数组）。
    if (const auto* pj = o.find("plan_json"); pj != nullptr && pj->is_string()) {
        const std::string raw_plan = common::trim_ascii(pj->as_string());
        if (raw_plan.empty()) {
            cfg.plan_error = "家具制作队列 JSON 为空，请先在家具制作选项或工具面板填写队列后再运行";
        } else {
            auto nested = ::petit::parse_json(raw_plan);
            if (!nested.ok()) {
                cfg.plan_error = "家具制作队列 plan_json 解析失败，请检查 JSON 语法";
            } else if (nested.value.is_object()) {
                JsonValue plan_obj = std::move(nested.value);
                if (const auto* ak = plan_obj.find("account_key"); ak != nullptr && ak->is_string()) {
                    nested_account_key = common::trim_ascii(ak->as_string());
                }
                if (plan_obj.find("session") == nullptr && plan_obj.find("queue") != nullptr) {
                    plan_obj.set("session", "ui_craft_queue");
                }
                auto plan_res = CraftPlan::parse_value(plan_obj);
                if (plan_res.ok()) {
                    cfg.plan = std::move(plan_res.value);
                    cfg.plan_valid = true;
                } else {
                    cfg.plan_error = plan_res.error;
                }
            } else if (nested.value.is_array()) {
                JsonValue wrapped = JsonValue::object();
                wrapped.set("session", "ui_craft_queue");
                wrapped.set("queue", std::move(nested.value));
                auto plan_res = CraftPlan::parse_value(wrapped);
                if (plan_res.ok()) {
                    cfg.plan = std::move(plan_res.value);
                    cfg.plan_valid = true;
                } else {
                    cfg.plan_error = plan_res.error;
                }
            } else {
                cfg.plan_error = "家具制作队列 plan_json 必须为 JSON 对象或数组";
            }
        }
    } else if (o.find("queue") == nullptr && o.find("session") == nullptr) {
        cfg.plan_error = "家具制作队列为空，请先在选项 CraftQueue_PlanJson 中填写制作队列 JSON";
    } else {
        auto plan_res = CraftPlan::parse_value(o);
        if (plan_res.ok()) {
            cfg.plan = std::move(plan_res.value);
            cfg.plan_valid = true;
        } else {
            cfg.plan_error = plan_res.error;
        }
    }

    auto normalize_account_key = [](std::string_view raw) -> std::string {
        const std::string trimmed = common::trim_ascii(raw);
        // "default" 占位账号键必须跳过，避免覆盖实机 UID 识别或污染多账号同步总线。
        return common::ieq_ascii(trimmed, "default") ? std::string() : trimmed;
    };
    if (const auto* v = o.find("account_key"); v && v->is_string()) {
        cfg.account_key = normalize_account_key(v->as_string());
    }
    if (cfg.account_key.empty() && !nested_account_key.empty()) {
        cfg.account_key = normalize_account_key(nested_account_key);
    }
    if (const auto* p = o.find("platform"); p && p->is_string() && common::ieq_ascii(p->as_string(), "pc")) {
        cfg.stepper_offsets = CraftQueueStepperOffsets::pc_defaults();
    }
    if (const auto* off = o.find("stepper_offsets"); off && off->is_object()) {
        if (const auto* v = off->find("plus_dx"); v && v->is_number()) cfg.stepper_offsets.plus_dx = v->as_int(cfg.stepper_offsets.plus_dx);
        if (const auto* v = off->find("plus_dy"); v && v->is_number()) cfg.stepper_offsets.plus_dy = v->as_int(cfg.stepper_offsets.plus_dy);
        if (const auto* v = off->find("minus_dx"); v && v->is_number()) cfg.stepper_offsets.minus_dx = v->as_int(cfg.stepper_offsets.minus_dx);
        if (const auto* v = off->find("minus_dy"); v && v->is_number()) cfg.stepper_offsets.minus_dy = v->as_int(cfg.stepper_offsets.minus_dy);
    }
    if (const auto* v = o.find("max_drags"); v && v->is_number()) cfg.max_drags = std::clamp(v->as_int(kCraftQueueMaxDrags), 1, 500);
    if (const auto* v = o.find("result_timeout_s"); v && v->is_number()) cfg.result_timeout_s = std::clamp(v->as_double(kCraftQueueResultTimeoutS), 1.0, 120.0);
    if (const auto* v = o.find("no_answer_s"); v && v->is_number()) cfg.no_answer_s = std::clamp(v->as_double(kCraftQueueNoAnswerS), 0.5, 60.0);
    return cfg;
}

JsonValue build_craft_queue_sync_metric_json(const CraftQueueResult& result, bool finished) {
    JsonValue queue_arr = JsonValue::array();
    for (const auto& order : result.queue) {
        JsonValue item = JsonValue::object();
        item.set("id", order.id);
        item.set("name", order.name);
        item.set("count", order.count);
        item.set("made", order.made);
        item.set("state", order.state);
        JsonValue lack_obj = JsonValue::object();
        for (const auto& [mat, qty] : order.lacking) lack_obj.set(mat, qty);
        item.set("lacking", std::move(lack_obj));
        queue_arr.push_back(std::move(item));
    }
    JsonValue crafted_arr = JsonValue::array();
    for (const auto& name : result.crafted) crafted_arr.push_back(name);
    JsonValue carried_arr = JsonValue::array();
    for (const auto& name : result.carried) carried_arr.push_back(name);

    const std::string status = !finished
                                   ? std::string("running")
                                   : (result.ok ? std::string("succeeded")
                                                : (result.stopped ? std::string("stopped")
                                                                  : std::string("failed")));

    JsonValue obj = JsonValue::object();
    obj.set("phase", "craft_queue_sync");
    obj.set("session", result.session);
    obj.set("account_key", result.account_key);
    obj.set("finished", finished);
    obj.set("status", status);
    obj.set("queue", std::move(queue_arr));
    obj.set("crafted", std::move(crafted_arr));
    obj.set("carried", std::move(carried_arr));
    return obj;
}

CraftQueueResult run_craft_queue(TaskContext& ctx,
                                 const CraftQueueConfig& cfg,
                                 const CraftQueueCatalog* catalog_override,
                                 const CookingDetector* cooking_override) {
    CraftQueueResult res{};
    res.session = cfg.plan.session;
    res.account_key = cfg.account_key;
    res.queue = cfg.plan.orders;

    if (!cfg.plan_valid || cfg.plan.orders.empty()) {
        res.stop_reason = "invalid_plan";
        res.message = cfg.plan_error.empty() ? "家具制作队列参数无效" : ("家具制作未开始：" + cfg.plan_error);
        detail::emit_err(ctx, res.message);
        return res;
    }
    if (!ctx.frames || !ctx.touch || !ctx.clock || !ctx.ocr) {
        res.stop_reason = "missing_dependencies";
        res.message = "家具制作队列缺少必要运行依赖";
        return res;
    }

    CraftQueueCatalog owned_catalog;
    const CraftQueueCatalog* catalog = catalog_override;
    if (catalog == nullptr) {
        (void)owned_catalog.load_from_resolver(ctx.resolver);
        catalog = &owned_catalog;
    }
    if (catalog != nullptr) {
        for (auto& order : res.queue) {
            if (order.id.empty()) {
                if (auto looked_up = catalog->lookup_id_by_name(order.name); looked_up.has_value()) {
                    order.id = std::move(*looked_up);
                }
            }
        }
    }
    const CookingDetector* cooking = (cooking_override != nullptr)
                                         ? cooking_override
                                         : ((ctx.vision != nullptr) ? &ctx.vision->cooking : nullptr);

    CraftQueueRunner runner(ctx, cfg, *catalog, cooking, res);
    runner.run();
    return res;
}

bool execute_craft_queue_action(TaskContext& ctx, std::string_view param_json) {
    const auto res = run_craft_queue(ctx, CraftQueueConfig::from_json(param_json));
    if (res.ok) detail::emit_ok(ctx, res.message);
    else if (res.stopped) detail::emit_warn(ctx, res.message);
    else detail::emit_err(ctx, res.message);
    return res.ok;
}

} // namespace petit
