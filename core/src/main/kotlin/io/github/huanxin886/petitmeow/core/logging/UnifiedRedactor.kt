package io.github.huanxin886.petitmeow.core.logging

import kotlinx.serialization.json.JsonArray
import kotlinx.serialization.json.JsonElement
import kotlinx.serialization.json.JsonNull
import kotlinx.serialization.json.JsonObject
import kotlinx.serialization.json.JsonPrimitive

/**
 * 跨模块脱敏配置档位：
 * - [LOCAL_DIAG]：本地日志落盘、结构化诊断事件与诊断 ZIP 导出（全量覆盖 IPv4/IPv6/`adb://`/`tcp:`/`raw_ocr`/`device_serial`/UID/Token/Cookie/PIN/API Key/兑换码/邮箱/昵称/本地路径）；
 * - [EXTERNAL_TELEMETRY]：远端遥测与 AI 日志诊断外发（最严格外发）；
 * - [AI_REDEEM_EXTRACT]：公告兑换码提取发往 LLM 前的脱敏（剥离 PII 与凭据，但显式跳过兑换码前缀/标签及宽泛 `cdk`/`token`，防止误抹待提取公开兑换码）。
 */
enum class RedactionProfile {
    LOCAL_DIAG,
    EXTERNAL_TELEMETRY,
    AI_REDEEM_EXTRACT,
}

/**
 * 全仓唯一脱敏管道（纯 Kotlin，零 Android 依赖，可跨 `:core` / `:app` / JVM 单测复用）。
 *
 * 统一收口原分散在 `ObservabilityRedactor`、`TelemetryScrubber`、`ServiceBootLogger`、`RunLogFilter`、
 * `AiSecretScrubber`、`AiRedeemCodeExtractor`、`SecretRedaction` 与 `RootServiceStarter` 的全部脱敏规则，
 * 消除规则互相盲区并保证严格幂等。
 *
 * 注意：正则中所有中文与全角符号均采用 `\uXXXX` 转义，避免触发源码中文字面量 i18n 门禁。
 */
object UnifiedRedactor {
    const val REDACTED_UID = "[REDACTED_UID]"
    const val REDACTED_NAME = "[REDACTED_NAME]"
    const val REDACTED_CODE = "[REDACTED_CODE]"
    const val REDACTED_SECRET = "[REDACTED_SECRET]"
    const val REDACTED_EMAIL = "[REDACTED_EMAIL]"
    const val REDACTED_PIN = "[REDACTED_PIN]"
    const val REDACTED_PATH = "[REDACTED_PATH]"
    const val REDACTED_CRED = "[REDACTED_CRED]"
    const val REDACTED_ADDRESS = "[REDACTED_ADDRESS]"
    const val REDACTED_OCR = "[REDACTED_OCR]"
    const val REDACTED_DEPTH_LIMIT = "[REDACTED_DEPTH_LIMIT]"
    const val SECRET_MASK = "***"
    const val MAX_SEMANTIC_REDACT_DEPTH = 64

    private const val MIN_DYNAMIC_SECRET_LEN = 4
    private const val MAX_EVIDENCE_VALUE_LEN = 256
    private const val BOOTSTRAP_TOKEN_PREFIX_MIN_LEN = 16
    private const val BOOTSTRAP_TOKEN_PREFIX_LEN = 8

    /** 跳过已经脱敏的 `[REDACTED_*]` 与动态密钥掩码 `***`（含转义引号形式），保证多次调用幂等且不破坏既有掩码格式 */
    private const val NOT_REDACTED_OR_MASK =
        """(?!(?:\\"|")?\[REDACTED_[A-Z_]+](?:\\"|")?)(?!'?\[REDACTED_[A-Z_]+]'?)(?!(?:\\"|["'])?\*{3}(?:\\"|["'])?(?:[\s,;&)\]}>]|$))"""

    /** 跳过已被替换的 `Bearer [REDACTED_*]` 等凭证头，避免二次覆盖破坏协议前缀 */
    private const val NOT_REDACTED_AUTH_SCHEME =
        """(?!(?:\\"|["'])?(?:bearer|basic|token|digest)\s+\[REDACTED_)"""

    /** 键名可选引号（支持普通 JSON `"` 与内嵌转义 JSON `\"`） */
    private const val OPT_KEY_QUOTE = """(?:\\"|")?"""

    /** 普通双引号值：支持 `\"` 与 `\\` 转义，避免截断在转义引号处泄露尾部 */
    private const val DOUBLE_QUOTED_VAL = """"(?:\\.|[^"\\\r\n])*""""

    /** 普通单引号值：支持 `\'` 与 `\\` 转义 */
    private const val SINGLE_QUOTED_VAL = """'(?:\\.|[^'\\\r\n])*'"""

    /** 内嵌转义 JSON 值 `\"...\"`：正确消费 `\\\\`（4 反斜杠）、`\\\"`（转义引号）与 `\\x`/`\x`，停在闭合 `\"` */
    private const val ESCAPED_DOUBLE_QUOTED_VAL =
        """\\"(?:\\\\\\\\|\\\\\\"|\\\\[^"\\\r\n]|\\[^"\\\r\n]|[^"\\\r\n])*\\""""

    /** 统一键值右值原语（优先匹配转义引号串，再匹配普通引号串，最后匹配非空白裸值） */
    private const val KV_VALUE_ATOM =
        """(?:$ESCAPED_DOUBLE_QUOTED_VAL|$DOUBLE_QUOTED_VAL|$SINGLE_QUOTED_VAL|[^\s,;&)\]}>"']+)"""

    private val ALREADY_REDACTED_RE = Regex("""^(?:\\"|["'])?\[REDACTED_[A-Z_]+](?:\\"|["'])?$""")

    // 1. URL 内嵌凭证（https://user:pass@host 或 https://key@host）；须早于 EMAIL_RE 执行
    private val URL_CRED_RE = Regex(
        """(?i)\b([a-z][a-z0-9+.-]*://)(?!\[REDACTED_CRED]@)([^/\s:@]+(?::[^/\s@]+)?@)""",
    )

    // 2. Authorization 请求头与裸 Bearer Token（保留协议前缀以满足遥测与日志排障契约；支持转义 JSON 键与值）
    private val AUTH_HEADER_RE = Regex(
        """(?i)($OPT_KEY_QUOTE\bauthorization\b$OPT_KEY_QUOTE\s*[:\uFF1A=]\s*$OPT_KEY_QUOTE(?:bearer|basic|token|digest)\s+)$NOT_REDACTED_OR_MASK[^\s,;'"`\r\n\\]+""",
    )
    private val BEARER_TOKEN_RE = Regex(
        """(?i)\b(bearer\s+)$NOT_REDACTED_OR_MASK[A-Za-z0-9._~+/=-]{6,}""",
    )

    // 3. 自建遥测采集密钥（pmk_<hex>）与无键名前缀的裸 API Key（sk-* / AIza* / gh* / AKIA*）
    private val PMK_KEY_RE = Regex(
        """(?i)(?<![A-Za-z0-9])pmk_[0-9a-f]{16,}""",
    )
    private val BARE_API_KEY_RE = Regex(
        """(?i)(?<![A-Za-z0-9_-])(?:sk-(?:(?:proj|ant|live|test)-)?[a-z0-9._-]{8,}|aiza[0-9a-z_-]{20,}|gh[pousr]_[a-z0-9]{16,}|github_pat_[a-z0-9_]{20,}|akia[0-9a-z]{16})(?![A-Za-z0-9_-])""",
    )

    // 4. 邮箱地址（含 SMTP 发件/收件地址）
    private val EMAIL_RE = Regex(
        """(?i)(?<![A-Za-z0-9._%+-])[A-Za-z0-9._%+-]+@[A-Za-z0-9.-]+\.[A-Z]{2,}(?![A-Za-z0-9.-])""",
    )

    // 5. 兑换码 / 礼包码：固定前缀 XBGD* / MWDX* 与带标签写法（AI_REDEEM_EXTRACT 档位显式跳过）
    private val REDEEM_PREFIX_RE = Regex(
        """(?i)(?<![A-Za-z0-9_-])(?:XBGD|MWDX)[A-Za-z0-9_-]*""",
    )
    private val REDEEM_LABELED_RE = Regex(
        """(?i)($OPT_KEY_QUOTE(?:\u5151\u6362\u7801|\u793C\u5305\u7801|\b(?:redeem|gift)[_\s-]?codes?\b)$OPT_KEY_QUOTE\s*[:\uFF1A=]\s*)$NOT_REDACTED_OR_MASK(?:$ESCAPED_DOUBLE_QUOTED_VAL|$DOUBLE_QUOTED_VAL|$SINGLE_QUOTED_VAL|[A-Za-z0-9_-]+)""",
    )

    // 6. 敏感键值（完整版覆盖全部凭据、令牌、CDK、星空码、SMTP/邮件口令与 Cookie）
    private val SECRET_KV_RE = Regex(
        """(?i)($OPT_KEY_QUOTE(?:\b(?:shizuku[_\s-]?token|binder[_\s-]?token|github[_\s-]?token|mirrorchyan[_\s-]?cdk|cdk|visit[_\s-]?star[_\s-]?code|star[_\s-]?code|access[_\s-]?token|refresh[_\s-]?token|id[_\s-]?token|auth[_\s-]?token|session[_\s-]?token|api[_\s-]?key|secret[_\s-]?key|client[_\s-]?secret|private[_\s-]?key|smtp[_\s-]?(?:pass(?:word)?|pwd|auth|secret|user(?:name)?)|mail[_\s-]?(?:pass(?:word)?|pwd|auth)|pass(?:word)?|passwd|pwd|token|secret|authorization|set-cookie|cookie)\b|\u661F\u7A7A\u7801|\u5BC6\u7801|\u6388\u6743\u7801|\u4EE4\u724C)$OPT_KEY_QUOTE\s*[:\uFF1A=]\s*)$NOT_REDACTED_OR_MASK$NOT_REDACTED_AUTH_SCHEME$KV_VALUE_ATOM""",
    )

    // 兑换码提取专用敏感键值：剥离密码/明确 Token/API Key/Cookie，保留公告中常见 `cdk` 与宽泛 `token`（如 Bonus token）
    private val SECRET_KV_REDEEM_SAFE_RE = Regex(
        """(?i)($OPT_KEY_QUOTE(?:\b(?:shizuku[_\s-]?token|binder[_\s-]?token|github[_\s-]?token|access[_\s-]?token|refresh[_\s-]?token|id[_\s-]?token|auth[_\s-]?token|session[_\s-]?token|api[_\s-]?key|secret[_\s-]?key|client[_\s-]?secret|private[_\s-]?key|smtp[_\s-]?(?:pass(?:word)?|pwd|auth|secret|user(?:name)?)|mail[_\s-]?(?:pass(?:word)?|pwd|auth)|pass(?:word)?|passwd|pwd|secret|authorization|set-cookie|cookie)\b|\u5BC6\u7801|\u6388\u6743\u7801)$OPT_KEY_QUOTE\s*[:\uFF1A=]\s*)$NOT_REDACTED_OR_MASK$NOT_REDACTED_AUTH_SCHEME$KV_VALUE_ATOM""",
    )

    // 7. 锁屏 PIN / 手势 / 解锁码（含冒号/等号写法与空格后 4-12 位数字；\b 避免误伤 spin）
    private val PIN_KV_RE = Regex(
        """(?i)($OPT_KEY_QUOTE(?:\b(?:unlock[_\s-]?pin|lock[_\s-]?pin|lockscreen[_\s-]?(?:pin|password|code)|pin[_\s-]?code|pin|unlock[_\s-]?gesture|lock[_\s-]?pattern)\b|\u89E3\u9501\u7801|\u9501\u5C4F\u5BC6\u7801)$OPT_KEY_QUOTE\s*[:\uFF1A=]\s*)$NOT_REDACTED_OR_MASK$KV_VALUE_ATOM""",
    )
    private val PIN_SPACE_RE = Regex(
        """(?i)(\b(?:unlock[_\s-]?)?pin(?:[_\s-]?code)?\b\s+)(?:\\"\d{4,12}\\"|"\d{4,12}"|'\d{4,12}'|\d{4,12}\b)""",
    )

    // 8. 原始 OCR 全屏文本键值
    private val OCR_KV_RE = Regex(
        """(?i)($OPT_KEY_QUOTE(?:\b(?:raw[_\s-]?ocr|ocr[_\s-]?text|full[_\s-]?ocr|screen[_\s-]?text|recognized[_\s-]?text|ocr[_\s-]?lines)\b)$OPT_KEY_QUOTE\s*[:\uFF1A=]\s*)$NOT_REDACTED_OR_MASK$KV_VALUE_ATOM""",
    )

    // 9. 设备地址、序列号、getprop 敏感硬件标识、ADB/TCP 与 IPv6/IPv4
    private val ADDR_KV_RE = Regex(
        """(?i)($OPT_KEY_QUOTE(?:\b(?:device[_\s-]?address|adb[_\s-]?address|connect[_\s-]?address|device[_\s-]?serial)\b)$OPT_KEY_QUOTE\s*[:\uFF1A=]\s*)$NOT_REDACTED_OR_MASK$KV_VALUE_ATOM""",
    )
    private val GETPROP_SENSITIVE_RE = Regex(
        """(?i)(\[(?:ro\.serialno|ro\.boot\.serialno|ril\.serialnumber|ro\.boot\.wifimacaddr|ro\.boot\.btmacaddr|persist\.radio\.imei\d*|persist\.sys\.usb\.serial|net\.hostname)]\s*:\s*\[)(?!\[REDACTED_)[^\]]*(])""",
    )
    private val ADB_OR_TCP_ADDR_RE = Regex(
        """(?i)\b(?:adb://[^\s,;'"`]+|tcp:\d{2,5}\b)""",
    )
    private val IPV6_PORT_RE = Regex(
        """\[[0-9a-fA-F:]{2,}]:\d{1,5}""",
    )
    private val IPV6_BARE_RE = Regex(
        """(?i)(?<![A-Za-z0-9_:.])(?:(?:[0-9a-f]{1,4}:){7}[0-9a-f]{1,4}|(?:[0-9a-f]{1,4}:){2,6}:[0-9a-f]{1,4}(?::[0-9a-f]{1,4}){0,4}|[0-9a-f]{1,4}::(?:[0-9a-f]{1,4}:){1,5}[0-9a-f]{1,4}|(?:fe80|fc[0-9a-f]{2}|fd[0-9a-f]{2}|2[0-9a-f]{3})::[0-9a-f]{1,4}(?::[0-9a-f]{1,4}){0,5}|::ffff:(?:25[0-5]|2[0-4]\d|1?\d?\d)(?:\.(?:25[0-5]|2[0-4]\d|1?\d?\d)){3}|::1)(?![A-Za-z0-9_:.])""",
    )
    private val IPV4_PORT_RE = Regex(
        """(?<![\d.])(?:(?:25[0-5]|2[0-4]\d|1?\d?\d)\.){3}(?:25[0-5]|2[0-4]\d|1?\d?\d)(?::\d{1,5})?(?![\d.])""",
    )

    // 10. UID（覆盖 UID: 123 / UID：123 / UID 123 / UID123 / "uid": "123" / \"uid\":\"123\" / player_uid / 用户ID / 账号ID；保护 uuid / guid / task_id / error_code）
    private val UID_RE = Regex(
        """(?i)($OPT_KEY_QUOTE(?:(?<![A-Za-z0-9_])(?:player[_\s-]?uid|uid)\b|(?:\u7528\u6237\s*id|\u8D26\u53F7\s*id))$OPT_KEY_QUOTE\s*[:\uFF1A=]\s*|(?<![A-Za-z0-9_])(?:player[_\s-]?uid|uid)\s+|(?:\u7528\u6237\s*id|\u8D26\u53F7\s*id)\s+|(?<![A-Za-z0-9_])(?:player[_\s-]?uid|uid))(?:\\"\d+\\"|"\d+"|'\d+'|\d+)(?![A-Za-z0-9_])""",
    )

    // 11. 角色昵称 / 用户名标签
    private val NICKNAME_KV_RE = Regex(
        """(?i)($OPT_KEY_QUOTE(?:\b(?:nick(?:[_\s-]?name)?|role[_\s-]?name|char(?:acter)?[_\s-]?name|player[_\s-]?name|user[_\s-]?name|account[_\s-]?name|display[_\s-]?name)\b|\u89D2\u8272\u6635\u79F0|\u89D2\u8272\u540D|\u73A9\u5BB6\u6635\u79F0|\u6635\u79F0)$OPT_KEY_QUOTE\s*[:\uFF1A=]\s*)$NOT_REDACTED_OR_MASK$KV_VALUE_ATOM""",
    )

    // 12. 本地绝对路径（Android /data, /sdcard, /storage, /mnt, /cache 与 Windows 单/双反斜杠盘符路径）
    private val ANDROID_PATH_RE = Regex(
        """(?<![A-Za-z0-9_])/(?:data|sdcard|storage|mnt|cache)(?:/[^\s,;'"`)\]}>]+)+""",
    )
    private val WINDOWS_PATH_RE = Regex(
        """(?<![A-Za-z0-9_])[A-Za-z]:\\{1,2}(?:[^\s,;'"`)\]}>\\]+(?:\\{1,2})?)+""",
    )

    /** 敏感结构化键名（全量合并 ObservabilityRedactor + TelemetryScrubber + ServiceBootLogger） */
    private val SENSITIVE_KEY_RE = Regex(
        """(?i)(?:^|[._\-\s])(?:""" +
            """uid|player_?uid|user_?id|account_?id|""" +
            """nick(?:name)?|role_?name|char(?:acter)?_?name|player_?name|user_?name|account_?name|display_?name|""" +
            """redeem|redeem_?codes?|gift_?codes?|cdk|visit_?star_?code|star_?code|""" +
            """shizuku_?token|binder_?token|github_?token|auth_?token|access_?token|refresh_?token|id_?token|session_?token|token|""" +
            """api_?key|apikey|secret_?key|private_?key|client_?secret|credential|secret|""" +
            """smtp_?pass(?:word)?|smtp_?pwd|smtp_?auth|smtp_?secret|smtp_?user(?:name)?|mail_?pass(?:word)?|""" +
            """password|passwd|pwd|authorization|set-cookie|cookie|""" +
            """email|e_?mail|""" +
            """lock_?pin|unlock_?pin|pin_?code|pin|lockscreen|unlock_?gesture|gesture_?points|lock_?pattern|""" +
            """raw_?ocr|ocr_?text|full_?ocr|screen_?text|full_?text|recognized_?text|ocr_?lines|""" +
            """device_?address|adb_?address|connect_?address|endpoint|serial|device_?serial|ip_?address|ipv4|ipv6|mac_?address|bssid|ssid""" +
            """)(?:$|[._\-\s])|\u6635\u79F0|\u89D2\u8272\u540D|\u5151\u6362\u7801|\u793C\u5305\u7801|\u661F\u7A7A\u7801|\u5BC6\u7801|\u90AE\u7BB1|\u6388\u6743\u7801|\u4EE4\u724C|\u89E3\u9501\u7801""",
    )

    private val SAFE_KEY_ALLOWLIST: Set<String> = setOf(
        "execution_id",
        "executionid",
        "task_id",
        "task.id",
        "taskid",
        "task_instance_id",
        "taskinstanceid",
        "source_task_id",
        "event_id",
        "eventid",
        "sentry.event_id",
        "cause_event_id",
        "causeeventid",
        "app_session_id",
        "appsessionid",
        "attempt_id",
        "attemptid",
        "display_id",
        "displayid",
        "frame_id",
        "frameid",
        "step_id",
        "stepid",
        "node_id",
        "nodeid",
        "failure.node_id",
        "terminal_failure.node_id",
        "run_id",
        "run.id",
        "runid",
        "trace.id",
        "trace_id",
        "span.id",
        "span_id",
        "island_id",
        "error_code",
        "error.code",
        "reason_code",
        "reason.code",
        "task_group",
        "task.group",
        "display_mode",
        "display.mode",
        "fps_avg",
        "fps_p50",
        "fps_p95",
        "step_count",
        "manualresolutionpinned",
        "manual_resolution_pinned",
        "prompt_tokens",
        "completion_tokens",
        "total_tokens",
        "max_tokens",
    )

    /** `AI_REDEEM_EXTRACT` 档位下仅放行的精确兑换码键名（杜绝 `redeem_api_key`/`redeem_secret`/`gift_code_token` 绕过脱敏）。 */
    private val REDEEM_EXTRACT_KEY_ALLOWLIST: Set<String> = setOf(
        "redeem",
        "redeem_code",
        "redeem_codes",
        "gift_code",
        "gift_codes",
        "cdk",
    )

    /** 双端 `CONFIG_ACK` 语义脱敏契约（与 C++ `telemetry_redact.cpp` 1:1 对齐）：精确敏感键（ASCII 小写）。 */
    private val SEMANTIC_EXACT_SENSITIVE_KEYS: Set<String> = setOf(
        "star_code",
        "visit_star_code",
        "custom_codes",
        "online_codes",
        "skip_codes",
        "starcode",
        "visitstarcode",
        "customcodes",
        "onlinecodes",
        "skipcodes",
        "uid",
        "player_uid",
        "playeruid",
        "account_id",
        "accountid",
        "user_id",
        "userid",
    )

    /** 双端 `CONFIG_ACK` 语义脱敏契约：排除的 LLM token 计数字段（ASCII 小写）。 */
    private val SEMANTIC_TOKEN_COUNT_ALLOWLIST: Set<String> = setOf(
        "prompt_tokens",
        "completion_tokens",
        "total_tokens",
        "max_tokens",
    )

    /** 双端 `CONFIG_ACK` 语义脱敏契约：敏感键子串列表（ASCII 小写）。 */
    private val SEMANTIC_SENSITIVE_SUBSTRINGS: List<String> = listOf(
        "secret",
        "cookie",
        "password",
        "api_key",
        "apikey",
        "cdk",
        "redeem_code",
        "redeemcode",
        "token",
    )

    /** 过滤出可用于动态替换的密钥（长度 >= 4、去重、按长度降序，避免短子串先换留下尾巴）。 */
    @JvmStatic
    fun filterRedactableSecrets(secrets: Collection<String>): List<String> =
        secrets.asSequence()
            .filter { it.length >= MIN_DYNAMIC_SECRET_LEN }
            .distinct()
            .sortedByDescending { it.length }
            .toList()

    /** 仅执行动态明文密钥替换；[orderedSecrets] 建议先经 [filterRedactableSecrets] 预处理。 */
    @JvmStatic
    fun redactDynamicSecrets(
        text: String,
        orderedSecrets: Collection<String>,
        mask: String = REDACTED_SECRET,
    ): String {
        if (text.isEmpty() || orderedSecrets.isEmpty()) return text
        var current = text
        for (secret in orderedSecrets) {
            if (secret.length >= MIN_DYNAMIC_SECRET_LEN) {
                current = current.replace(secret, mask)
            }
        }
        return current
    }

    /**
     * 统一纯文本脱敏入口（幂等：对已脱敏文本再次调用不会破坏占位符）。
     *
     * @param dynamicSecretMask 动态密钥替换占位符；默认 [REDACTED_SECRET]，与既有日志导出/遥测契约对齐时可传 [SECRET_MASK]。
     */
    @JvmStatic
    fun redactText(
        input: String,
        profile: RedactionProfile = RedactionProfile.LOCAL_DIAG,
        dynamicSecrets: Collection<String> = emptyList(),
        dynamicSecretMask: String = REDACTED_SECRET,
    ): String {
        if (input.isEmpty()) return input
        val orderedSecrets = if (dynamicSecrets.isEmpty()) emptyList() else filterRedactableSecrets(dynamicSecrets)
        var text = if (orderedSecrets.isEmpty()) {
            input
        } else {
            redactDynamicSecrets(input, orderedSecrets, dynamicSecretMask)
        }

        text = URL_CRED_RE.replace(text) { m -> "${m.groupValues[1]}$REDACTED_CRED@" }
        text = replacePreservingPrefix(AUTH_HEADER_RE, text, REDACTED_SECRET)
        text = replacePreservingPrefix(BEARER_TOKEN_RE, text, REDACTED_SECRET)
        text = PMK_KEY_RE.replace(text, REDACTED_CRED)
        text = BARE_API_KEY_RE.replace(text, REDACTED_SECRET)
        text = EMAIL_RE.replace(text, REDACTED_EMAIL)

        if (profile != RedactionProfile.AI_REDEEM_EXTRACT) {
            text = REDEEM_PREFIX_RE.replace(text, REDACTED_CODE)
            text = replacePreservingPrefix(REDEEM_LABELED_RE, text, REDACTED_CODE)
            text = replacePreservingPrefix(SECRET_KV_RE, text, REDACTED_SECRET)
        } else {
            text = replacePreservingPrefix(SECRET_KV_REDEEM_SAFE_RE, text, REDACTED_SECRET)
        }

        text = replacePreservingPrefix(PIN_KV_RE, text, REDACTED_PIN)
        text = replacePreservingPrefix(PIN_SPACE_RE, text, REDACTED_PIN)
        text = replacePreservingPrefix(OCR_KV_RE, text, REDACTED_OCR)
        text = replacePreservingPrefix(ADDR_KV_RE, text, REDACTED_ADDRESS)
        text = GETPROP_SENSITIVE_RE.replace(text) { m -> "${m.groupValues[1]}$REDACTED_ADDRESS${m.groupValues[2]}" }
        text = ADB_OR_TCP_ADDR_RE.replace(text, REDACTED_ADDRESS)
        text = IPV6_PORT_RE.replace(text, REDACTED_ADDRESS)
        text = IPV6_BARE_RE.replace(text, REDACTED_ADDRESS)
        text = IPV4_PORT_RE.replace(text, REDACTED_ADDRESS)
        text = replacePreservingPrefix(UID_RE, text, REDACTED_UID)
        text = replacePreservingPrefix(NICKNAME_KV_RE, text, REDACTED_NAME)
        text = ANDROID_PATH_RE.replace(text, REDACTED_PATH)
        text = WINDOWS_PATH_RE.replace(text, REDACTED_PATH)
        return text
    }

    /**
     * 判断结构化键名是否属于敏感键。
     *
     * @param emptyIsForbidden 兼容两类既有契约：`ObservabilityRedactor` 将空键名视为非法禁止导出（true），
     * `TelemetryScrubber` 对空键名返回 false。
     */
    @JvmStatic
    fun isSensitiveKey(
        key: String,
        profile: RedactionProfile = RedactionProfile.LOCAL_DIAG,
        emptyIsForbidden: Boolean = false,
    ): Boolean {
        val normalized = key.trim().lowercase()
        if (normalized.isEmpty()) return emptyIsForbidden
        if (normalized in SAFE_KEY_ALLOWLIST) return false
        if (profile == RedactionProfile.AI_REDEEM_EXTRACT && normalized in REDEEM_EXTRACT_KEY_ALLOWLIST) {
            return false
        }
        return SENSITIVE_KEY_RE.containsMatchIn(normalized)
    }

    /** 为命中的敏感结构化键名返回语义化脱敏占位符。 */
    @JvmStatic
    fun redactionForKey(key: String): String {
        val normalized = key.trim().lowercase()
        return when {
            normalized.contains("uid") || normalized.contains("account_id") || normalized.contains("user_id") ->
                REDACTED_UID
            normalized.contains("nick") || normalized.contains("role_name") ||
                normalized.contains("player_name") || normalized.contains("character_name") ||
                normalized.contains("char_name") || normalized.contains("user_name") ||
                normalized.contains("username") || normalized.contains("account_name") ||
                normalized.contains("display_name") || normalized.contains("\u6635\u79F0") ||
                normalized.contains("\u89D2\u8272\u540D") -> REDACTED_NAME
            normalized.contains("redeem") || normalized.contains("gift") ||
                normalized.contains("\u5151\u6362\u7801") || normalized.contains("\u793C\u5305\u7801") ->
                REDACTED_CODE
            normalized.contains("email") || normalized.contains("e_mail") ||
                normalized.contains("\u90AE\u7BB1") -> REDACTED_EMAIL
            normalized.contains("pin") || normalized.contains("gesture") ||
                normalized.contains("lockscreen") || normalized.contains("lock_pattern") ||
                normalized.contains("\u89E3\u9501\u7801") -> REDACTED_PIN
            normalized.contains("ocr") || normalized.contains("screen_text") ||
                normalized.contains("recognized_text") || normalized.contains("full_text") ->
                REDACTED_OCR
            normalized.contains("address") || normalized.contains("serial") ||
                normalized.contains("endpoint") || normalized.contains("ipv4") ||
                normalized.contains("ipv6") || normalized.contains("bssid") ||
                normalized.contains("ssid") -> REDACTED_ADDRESS
            else -> REDACTED_SECRET
        }
    }

    /**
     * 过滤结构化证据表：禁止键直接剔除，其余键的值经 [redactText] 脱敏并限长。
     */
    @JvmStatic
    fun sanitizeEvidence(
        raw: Map<String, String>,
        profile: RedactionProfile = RedactionProfile.LOCAL_DIAG,
        dynamicSecrets: Collection<String> = emptyList(),
        maxValueLength: Int = MAX_EVIDENCE_VALUE_LEN,
    ): Map<String, String> {
        if (raw.isEmpty()) return emptyMap()
        val out = linkedMapOf<String, String>()
        for ((k, v) in raw) {
            if (isSensitiveKey(k, profile = profile, emptyIsForbidden = true)) continue
            val clean = redactText(v, profile = profile, dynamicSecrets = dynamicSecrets)
            out[k] = if (clean.length > maxValueLength) {
                clean.take(maxValueLength) + "..."
            } else {
                clean
            }
        }
        return out
    }

    /** 脱敏 v1 [LogEvent] 文本字段，供 `SingleWriterLogStore.appendBatch` 入库前与导出共用。 */
    @JvmStatic
    fun redactLogEvent(
        event: LogEvent,
        profile: RedactionProfile = RedactionProfile.LOCAL_DIAG,
        dynamicSecrets: Collection<String> = emptyList(),
    ): LogEvent = event.copy(
        message = redactText(event.message, profile = profile, dynamicSecrets = dynamicSecrets),
        extraJson = redactText(event.extraJson, profile = profile, dynamicSecrets = dynamicSecrets),
    )

    /** 脱敏 v2 [StructuredLogEvent] 证据字段。 */
    @JvmStatic
    fun redactStructuredEvent(
        event: StructuredLogEvent,
        profile: RedactionProfile = RedactionProfile.LOCAL_DIAG,
        dynamicSecrets: Collection<String> = emptyList(),
    ): StructuredLogEvent = event.copy(
        evidence = sanitizeEvidence(event.evidence, profile = profile, dynamicSecrets = dynamicSecrets),
    )

    /**
     * 双端 `CONFIG_ACK` 语义敏感键判定（与 C++ `telemetry_redact.cpp` 逐规则 1:1 一致，先做 ASCII 空白裁剪再转 ASCII 小写）。
     */
    @JvmStatic
    fun isSensitiveSemanticKey(key: String): Boolean {
        val lower = toLowerAscii(trimAsciiWhitespace(key))
        if (lower in SEMANTIC_TOKEN_COUNT_ALLOWLIST) return false
        if (lower in SEMANTIC_EXACT_SENSITIVE_KEYS) return true
        return SEMANTIC_SENSITIVE_SUBSTRINGS.any { it in lower }
    }

    /**
     * 双端 `CONFIG_ACK` 递归语义值脱敏（与 C++ `telemetry_redact.cpp` 逐规则 1:1 一致）：
     * - `depth >= 64`：保守返回 `[REDACTED_DEPTH_LIMIT]`（无论 `sensitive` 真假）；
     * - Object：逐项 `childSensitive = sensitive || isSensitiveSemanticKey(k)` 递归清洗；
     * - Array：逐元素保持 `sensitive` 递归清洗；
     * - 标量：`!sensitive` 原样保留；`sensitive` 时仅 `null` 与 `""` 保留，其余非空字符串/数值/布尔一律替换为 `[REDACTED_SECRET]`。
     */
    @JvmStatic
    fun sanitizeSemanticElement(
        element: JsonElement,
        sensitive: Boolean = false,
        depth: Int = 0,
    ): JsonElement {
        if (depth >= MAX_SEMANTIC_REDACT_DEPTH) {
            return JsonPrimitive(REDACTED_DEPTH_LIMIT)
        }
        return when (element) {
            is JsonObject -> JsonObject(
                element.entries.associate { (k, v) ->
                    val childSensitive = sensitive || isSensitiveSemanticKey(k)
                    k to sanitizeSemanticElement(v, sensitive = childSensitive, depth = depth + 1)
                },
            )
            is JsonArray -> JsonArray(
                element.map { item ->
                    sanitizeSemanticElement(item, sensitive = sensitive, depth = depth + 1)
                },
            )
            is JsonNull -> element
            is JsonPrimitive -> {
                if (!sensitive || (element.isString && element.content.isEmpty())) {
                    element
                } else {
                    JsonPrimitive(REDACTED_SECRET)
                }
            }
        }
    }

    @JvmStatic
    fun sanitizeSemanticJsonObject(obj: JsonObject): JsonObject =
        sanitizeSemanticElement(obj, sensitive = false, depth = 0) as JsonObject

    /**
     * 脱敏 bootstrap 一次性令牌（兼容 Java 调用点 [com.aliothmoon.maafw.root.RootServiceStarter]）：
     * 标准 UUID（>=16 字符）仅保留前 8 位用于与拉起事件关联，严禁落盘完整令牌。
     */
    @JvmStatic
    fun redactBootstrapToken(token: String?): String {
        if (token == null) return "<empty>"
        val trimmed = token.trim()
        if (trimmed.isEmpty()) return "<empty>"
        if (trimmed.length < BOOTSTRAP_TOKEN_PREFIX_MIN_LEN) return SECRET_MASK
        return trimmed.substring(0, BOOTSTRAP_TOKEN_PREFIX_LEN) + SECRET_MASK
    }

    private fun trimAsciiWhitespace(raw: String): String {
        var start = 0
        var end = raw.length
        while (start < end && isAsciiSpace(raw[start])) start++
        while (end > start && isAsciiSpace(raw[end - 1])) end--
        return if (start == 0 && end == raw.length) raw else raw.substring(start, end)
    }

    private fun isAsciiSpace(ch: Char): Boolean =
        ch == ' ' || ch == '\t' || ch == '\r' || ch == '\n'

    private fun toLowerAscii(raw: String): String = buildString(raw.length) {
        for (ch in raw) {
            append(if (ch in 'A'..'Z') (ch.code + 32).toChar() else ch)
        }
    }

    private fun replacePreservingPrefix(regex: Regex, text: String, placeholder: String): String =
        regex.replace(text) { match ->
            val prefix = match.groupValues[1]
            val valuePart = match.value.substring(prefix.length)
            when {
                ALREADY_REDACTED_RE.matches(valuePart) -> match.value
                valuePart.length >= 4 && valuePart.startsWith("""\"""") && valuePart.endsWith("""\"""") ->
                    """$prefix\"$placeholder\""""
                valuePart.length >= 2 && valuePart.first() == '"' && valuePart.last() == '"' ->
                    """$prefix"$placeholder""""
                valuePart.length >= 2 && valuePart.first() == '\'' && valuePart.last() == '\'' ->
                    "$prefix'$placeholder'"
                else -> "$prefix$placeholder"
            }
        }
}
