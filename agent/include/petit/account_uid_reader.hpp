#pragma once

#include <filesystem>
#include <optional>
#include <string>
#include <string_view>
#include <vector>

#include "petit/coord_mapper.hpp"
#include "petit/image.hpp"
#include "petit/tasks.hpp"

namespace petit {

// 右下角 UID OCR 识别状态（区分无 UID 标签的子界面与标签截断/畸形）
enum class AccountUidStatus {
    NoLabel,
    MalformedOrTruncated,
    Recognized,
};

// 从 OCR 文本提取 UID 的结构化结果
struct UidTextMatch {
    AccountUidStatus status = AccountUidStatus::NoLabel;
    std::string uid;
};

// 右下角 UID OCR 识别结果（绝不对外暴露明文 UID，仅输出本地加盐哈希或 "unrecognized"）
struct AccountUidDetection {
    AccountUidStatus status = AccountUidStatus::NoLabel;
    bool recognized = false;
    // "acct_<16hex>" 或 "unrecognized"
    std::string account_hash = "unrecognized";
};

// 右下角 UID 识别与本地加盐哈希器（对齐上游 #449 / #731 与 Kotlin AccountScopedStats）
class AccountUidReader {
public:
    static constexpr std::size_t kUidExactLength = 9;
    static constexpr double kMinOcrScore = 0.65;

    // 1280x720 基准右下角 (240x40) UID 条区域，通过 CoordMapper 锚定缩放
    static Rect uid_ocr_roi(const CoordMapper& mapper);

    // 严格 9 位 ASCII 数字校验（对齐 #731：拒绝截断 6-8 位与尾部噪声 10+ 位）
    static bool is_valid_game_uid(std::string_view text);

    // 从右下角有序 OCR 文本解析 UID 状态（区分 NoLabel / MalformedOrTruncated / Recognized）
    static UidTextMatch parse_uid_from_texts(const std::vector<std::string>& texts);

    // 从右下角有序 OCR 文本提取严格 9 位 UID；截断或超长返回 std::nullopt
    static std::optional<std::string> extract_uid_from_texts(const std::vector<std::string>& texts);

    // 标准 FIPS 180-4 SHA-256 小写十六进制摘要（64 字符）
    static std::string sha256_hex(std::string_view input);

    // 与 Kotlin AccountScopedStats 保持字节级一致："acct_" + sha256(salt + ":" + uid).substr(0, 16)
    static std::string hash_uid_with_salt(std::string_view uid, std::string_view salt);

    // 按优先级解析本地盐值文件路径：PETIT_ACCOUNT_SALT_FILE > PI_USER_DATA_DIR/account_salt.bin > fallback_dir/account_salt.bin
    [[nodiscard]] static std::filesystem::path resolve_salt_path(
        const std::filesystem::path& fallback_dir = {});

    // 加载或生成本地随机 32 字节 hex salt（不落盘明文 UID；失败返空并通过 error_out 输出不含敏感值的错误原因）
    static std::string load_or_create_local_salt(const std::filesystem::path& salt_file,
                                                 std::string* error_out = nullptr);

    // 对当前帧右下角做一次 UID OCR 并在内存内直接哈希，返回 account_hash（绝不记录明文 UID）
    static AccountUidDetection detect_account_hash(TaskContext& ctx,
                                                   const ImageView& frame,
                                                   std::string_view salt,
                                                   double min_score = kMinOcrScore);

    // 上报 @@PETIT:METRIC@@ {"phase":"account_uid","account_hash":"..."}（NoLabel 时静默跳过，严禁携带明文 UID）
    static void emit_account_metric(TaskContext& ctx, const AccountUidDetection& detection);

    // 在任务动作或进游就绪入口尝试执行一次会话级去重 UID 识别并上报（NoLabel 不覆盖当前账号并带节流）
    static void maybe_detect_for_execution(TaskContext& ctx,
                                           const std::filesystem::path& result_dir);

    // 仅供单元测试重置进程级去重/节流缓存
    static void reset_execution_cache_for_test();
};

} // namespace petit
