#pragma once

#include <memory>
#include <optional>
#include <string>
#include <string_view>
#include <vector>

#include "petit/coord_mapper.hpp"
#include "petit/perception/lexicon/ui_lexicon.hpp"
#include "petit/resource_resolver.hpp"
#include "petit/types.hpp"

namespace petit::services::detail {

struct OverlayGuardProfile {
    std::vector<std::string> pure_exit_confirm_keywords = {
        "确定退出游戏", "确认退出游戏", "是否退出游戏", "是否确认退出",
    };
    std::string reward_owned_prefix = "持有";
    double reward_owned_min_score = 0.70;
    int max_reward_detail_recoveries = 2;
    double dismiss_sleep_s = 0.45;
    double friend_summary_sleep_s = 0.55;
    double call_hangup_sleep_s = 0.25;
};

struct OverlayNetworkProfile {
    double modal_center_x_720 = 640.0;
    double modal_center_y_720 = 360.0;
    double right_reconnect_fallback_x_720 = 752.0;
    double right_reconnect_fallback_y_720 = 454.0;
    double button_min_y_720 = 390.0;
    double retry_click_cooldown_s = 2.2;
    int ready_streak_need = 2;
    std::vector<std::string> disconnect_keywords = {
        "网络异常", "网络波动", "网络连接异常", "网络连接失败", "网络连接中断",
        "网络连接已断开", "网络断开", "网络中断", "网络错误", "连接异常",
        "连接已断开", "连接断开", "连接中断", "连接超时", "连接失败",
        "与服务器断开", "服务器连接失败", "服务器断开", "请重新登录", "重新登录(",
        "请检查网络", "断线重连",
    };
    std::vector<std::string> explicit_reconnect_btns = {"重新连接", "重连"};
    std::vector<std::string> generic_reconnect_btns = {"重新登录", "重试"};
    std::vector<std::string> confirm_btns = {"确定", "确认"};
    std::vector<std::string> exit_button_forbid = {"退出游戏", "退出", "离开", "关闭游戏", "取消"};
    std::vector<std::string> left_exit_btns = {"退出游戏", "退出", "离开"};
    std::vector<std::string> remote_login_risk = {
        "异地登录", "顶号", "其他设备登录", "已在其他设备", "登录状态已失效",
        "被迫下线", "别处登录", "在别处登录", "强制下线", "被踢下线",
        "账号已下线", "登录已失效", "登录失效", "登录已过期", "session expired",
    };
    std::vector<std::string> captcha_risk = {
        "图形验证码", "滑动验证", "行为验证", "安全验证", "人机验证", "请完成验证",
    };
    std::vector<std::string> account_restrict_risk = {
        "账号异常", "账号封禁", "封停", "风险提示", "环境异常",
    };
    std::vector<std::string> soft_manual_login_risk = {
        "验证码", "密码登录", "扫码登录", "账号登录", "手机登录", "请输入密码", "切换账号",
    };
    std::vector<std::string> title_reentry_keywords = {
        "开始游戏", "開始遊戲", "点击开始", "Start Game",
        "进入游戏", "進入遊戲", "点击进入", "Tap to Enter",
    };
};

// 按 resolver 签名缓存加载 l2_guards.json 的 overlay_guard / overlay_network 分节（热循环零重复读盘）。
[[nodiscard]] std::shared_ptr<const OverlayGuardProfile> load_overlay_guard_profile(const ResourceResolver* resolver);
[[nodiscard]] std::shared_ptr<const OverlayNetworkProfile> load_overlay_network_profile(const ResourceResolver* resolver);

// 识别人工登录/异地顶号/验证码/账号封禁风控关键词；命中返回风控类别串，否则返回空串。
[[nodiscard]] std::string detect_manual_login_risk(std::string_view joined_lower,
                                                   const OverlayNetworkProfile& cfg);

// 在居中网络断线弹窗 OCR 命中中筛选安全重连按钮坐标（严格避开左侧退出/取消与付费词）。
[[nodiscard]] std::optional<Point> locate_safe_reconnect_button(
    const std::vector<OcrHit>& hits,
    const CoordMapper& mapper,
    const perception::UiLexicon& lexicon,
    const OverlayNetworkProfile& cfg);

} // namespace petit::services::detail
