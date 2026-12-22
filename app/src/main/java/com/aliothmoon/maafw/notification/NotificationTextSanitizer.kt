package com.aliothmoon.maafw.notification

import kotlinx.serialization.json.JsonPrimitive

/**
 * 通知文本清洗、脱敏、渠道转义与安全截断原语
 *
 * 统一在报告构造与渠道格式化两道边界使用：
 * 1. 剥离控制字符、零宽字符与双向文本控制符（防止视觉欺骗与 API 400）；
 * 2. 遮蔽日志与任务报错中可能夹带的 Bearer / Token / URL 凭据；
 * 3. 提供纯 Kotlin HTML / Markdown / Discord / DingTalk / KMarkdown / JSON 转义与
 *    不切碎代理项对（emoji）的字符/UTF-8 字节截断，便于纯 JVM 单元测试验证。
 */
object NotificationTextSanitizer {

    private val BEARER_PATTERN = Regex("""(?i)\bBearer\s+[A-Za-z0-9._~+/=-]{8,}""")
    private val QQBOT_AUTH_PATTERN = Regex("""(?i)\bQQBot\s+[A-Za-z0-9._~+/=-]{8,}""")
    private val KEY_VALUE_SECRET_PATTERN = Regex(
        """(?i)\b(token|access_token|bot_token|api_key|apikey|app_secret|appsecret|client_secret|clientsecret|secret|password|passwd|sendkey|send_key|device_key)\s*([=:])\s*([^\s&,"'}{;]{4,})""",
    )
    private val URL_CREDENTIALS_PATTERN = Regex("""(https?://)([^:@/\s]+):([^@/\s]+)@""")
    private val TELEGRAM_BOT_TOKEN_PATTERN = Regex("""\bbot\d{6,}:[A-Za-z0-9_-]{20,}\b""")
    private val MULTI_SPACE_PATTERN = Regex("""[ \t]{2,}""")

    /** 遮蔽常见凭据片段，避免运行日志或错误详情把密钥外发到第三方推送群组。 */
    fun redactSecrets(text: String): String {
        if (text.isEmpty()) return text
        var result = BEARER_PATTERN.replace(text, "Bearer [REDACTED]")
        result = QQBOT_AUTH_PATTERN.replace(result, "QQBot [REDACTED]")
        result = TELEGRAM_BOT_TOKEN_PATTERN.replace(result, "bot[REDACTED]")
        result = URL_CREDENTIALS_PATTERN.replace(result, "$1[REDACTED]:[REDACTED]@")
        result = KEY_VALUE_SECRET_PATTERN.replace(result) { match ->
            "${match.groupValues[1]}${match.groupValues[2]}[REDACTED]"
        }
        return result
    }

    /** 清洗单行展示字段：去掉换行与不可见控制符、脱敏并限长。 */
    fun sanitizeInline(text: String, maxChars: Int = 240): String {
        if (text.isEmpty()) return ""
        val redacted = redactSecrets(text)
        val cleaned = buildString(redacted.length) {
            for (ch in redacted) {
                when {
                    ch == '\r' || ch == '\n' || ch == '\t' -> append(' ')
                    isForbiddenControlOrBidi(ch) -> Unit
                    else -> append(ch)
                }
            }
        }
        val collapsed = MULTI_SPACE_PATTERN.replace(cleaned, " ").trim()
        return safeTruncateChars(collapsed, maxChars)
    }

    /** 清洗多行字段（摘要/详情/日志）：统一换行为 `\n`、剔除控制符并脱敏。 */
    fun sanitizeMultiline(text: String, maxChars: Int = 1200): String {
        if (text.isEmpty()) return ""
        val redacted = redactSecrets(text)
            .replace("\r\n", "\n")
            .replace('\r', '\n')
        val cleaned = buildString(redacted.length) {
            for (ch in redacted) {
                when {
                    ch == '\n' -> append('\n')
                    ch == '\t' -> append(' ')
                    isForbiddenControlOrBidi(ch) -> Unit
                    else -> append(ch)
                }
            }
        }.trim()
        return safeTruncateChars(cleaned, maxChars)
    }

    /** 严格清洗 MIME Header / 标题行：禁止出现任何 `\r` / `\n` 与控制符，防止 Header 注入。 */
    fun sanitizeHeaderLine(text: String, maxChars: Int = 160): String =
        sanitizeInline(text, maxChars)

    /** 纯 Kotlin HTML 实体转义（不依赖 Android TextUtils，可在纯 JVM 单测稳定运行）。 */
    fun escapeHtml(text: String): String {
        if (text.isEmpty()) return ""
        return buildString(text.length + 16) {
            for (ch in text) {
                when (ch) {
                    '&' -> append("&amp;")
                    '<' -> append("&lt;")
                    '>' -> append("&gt;")
                    '"' -> append("&quot;")
                    '\'' -> append("&#39;")
                    else -> append(ch)
                }
            }
        }
    }

    /** Telegram HTML 模式官方仅要求对 `&` `<` `>` 转义，其余字符保持原样以减少字节消耗。 */
    fun escapeTelegramHtml(text: String): String {
        if (text.isEmpty()) return ""
        return buildString(text.length + 12) {
            for (ch in text) {
                when (ch) {
                    '&' -> append("&amp;")
                    '<' -> append("&lt;")
                    '>' -> append("&gt;")
                    else -> append(ch)
                }
            }
        }
    }

    /**
     * 在严格遵守最终转义后字符上限 [maxEscapedChars] 的前提下执行 Telegram HTML 转义：
     * 按完整码点/代理项对逐步累积，绝不从 `&amp;`/`&lt;`/`&gt;` 或 emoji 代理项对中间切断。
     */
    fun escapeTelegramHtmlWithinBudget(
        rawText: String,
        maxEscapedChars: Int,
        suffix: String = "...",
    ): String {
        if (rawText.isEmpty() || maxEscapedChars <= 0) return ""
        val full = escapeTelegramHtml(rawText)
        if (full.length <= maxEscapedChars) return full
        val effectiveSuffix = if (maxEscapedChars > suffix.length) suffix else ""
        val contentLimit = maxEscapedChars - effectiveSuffix.length
        val out = StringBuilder(maxEscapedChars)
        var i = 0
        while (i < rawText.length) {
            val ch = rawText[i]
            val unit = when {
                ch == '&' -> "&amp;"
                ch == '<' -> "&lt;"
                ch == '>' -> "&gt;"
                ch.isHighSurrogate() && i + 1 < rawText.length && rawText[i + 1].isLowSurrogate() -> {
                    val pair = rawText.substring(i, i + 2)
                    i++
                    pair
                }
                ch.isHighSurrogate() -> ""
                else -> ch.toString()
            }
            if (out.length + unit.length > contentLimit) break
            out.append(unit)
            i++
        }
        if (effectiveSuffix.isNotEmpty()) out.append(effectiveSuffix)
        return out.toString()
    }

    /** 通用 Markdown（Server 酱 / Gotify）动态值转义，防止鱼名/任务名里的特殊字符吃掉格式。 */
    fun escapeMarkdown(text: String): String = escapeChars(text, "\\*_`[]<>")

    /** Discord Embed Markdown 转义；同时避免 `@everyone` / `@here` 触发意外提及。 */
    fun escapeDiscordMarkdown(text: String): String =
        escapeChars(text, "\\*_`~>|")
            .replace("@everyone", "@\u200Beveryone")
            .replace("@here", "@\u200Bhere")

    /** 钉钉 Markdown 动态值转义。 */
    fun escapeDingTalkMarkdown(text: String): String = escapeChars(text, "\\*#_[]()>`")

    /** KOOK KMarkdown 动态值转义。 */
    fun escapeKMarkdown(text: String): String = escapeChars(text, "\\*~[]()`>")

    /** 代码块内防逃逸：把连续三个反引号替换为单引号，避免日志内容提前闭合围栏。 */
    fun sanitizeCodeFenceContent(text: String): String = text.replace("```", "'''")

    /** 行内代码反引号防逃逸：把单个反引号替换为单引号，避免内容提前闭合行内 code span。 */
    fun sanitizeInlineCodeContent(text: String): String = text.replace('`', '\'')

    /** RFC-8259 合规 JSON 字符串内容转义（不含外层引号），用于 CustomWebhook 占位符替换。 */
    fun escapeJsonStringContent(text: String): String =
        JsonPrimitive(text).toString().removeSurrounding("\"")

    /**
     * 按字符数（UTF-16 code units）安全截断，绝不在代理项对（emoji）中间切断。
     */
    fun safeTruncateChars(text: String, maxChars: Int, suffix: String = "..."): String {
        if (maxChars <= 0) return ""
        if (text.length <= maxChars) return text
        if (maxChars <= suffix.length) return text.substring(0, maxChars).trimEnd { it.isHighSurrogate() }
        val limit = maxChars - suffix.length
        return text.substring(0, limit).trimEnd { it.isHighSurrogate() } + suffix
    }

    /**
     * 按 UTF-8 字节数安全截断（用于钉钉请求体与 Bark APNs 4096B 红线），
     * 二分定位切点且绝不切碎代理项对。
     */
    fun safeTruncateUtf8(text: String, maxBytes: Int, suffix: String = "..."): String {
        if (maxBytes <= 0) return ""
        if (text.encodeToByteArray().size <= maxBytes) return text
        val suffixBytes = suffix.encodeToByteArray().size
        if (maxBytes <= suffixBytes) return prefixByUtf8(text, maxBytes)
        return prefixByUtf8(text, maxBytes - suffixBytes) + suffix
    }

    private fun prefixByUtf8(text: String, maxBytes: Int): String {
        var lo = 0
        var hi = text.length
        while (lo < hi) {
            val mid = (lo + hi + 1) / 2
            val candidate = text.substring(0, mid).trimEnd { it.isHighSurrogate() }
            if (candidate.encodeToByteArray().size <= maxBytes) {
                lo = mid
            } else {
                hi = mid - 1
            }
        }
        return text.substring(0, lo).trimEnd { it.isHighSurrogate() }
    }

    private fun escapeChars(text: String, targets: String): String {
        if (text.isEmpty()) return ""
        return buildString(text.length + 8) {
            for (ch in text) {
                if (ch in targets) append('\\')
                append(ch)
            }
        }
    }

    private fun isForbiddenControlOrBidi(ch: Char): Boolean {
        val code = ch.code
        return code in 0x00..0x1F ||
            code == 0x7F ||
            code in 0x200B..0x200D ||
            code == 0xFEFF ||
            code in 0x202A..0x202E ||
            code in 0x2066..0x2069
    }
}
