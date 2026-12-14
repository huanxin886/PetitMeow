#pragma once

#include <string_view>

namespace petit {

// 仅识别任务日志约定好的行首等级前缀；机器协议行会在调用本函数前由 log_from_ctx 原样透传。
struct UserLogLine {
    const char* level;
    std::string_view text;
};

constexpr UserLogLine classify_user_log(std::string_view msg) noexcept {
    if (msg.starts_with("[DBG] ")) return {"DEBUG", msg.substr(6)};
    if (msg.starts_with("[ok] ")) return {"OK", msg.substr(5)};
    if (msg.starts_with("[warn] ")) return {"WARN", msg.substr(7)};
    if (msg.starts_with("[err] ")) return {"ERR", msg.substr(6)};
    return {"INFO", msg};
}

} // namespace petit
