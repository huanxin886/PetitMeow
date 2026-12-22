package com.aliothmoon.maafw.telemetry

import com.aliothmoon.maafw.domain.SECRET_MASK
import com.aliothmoon.maafw.log.SecretRedaction
import io.github.huanxin886.petitmeow.core.logging.RedactionProfile
import io.github.huanxin886.petitmeow.core.logging.UnifiedRedactor
import io.sentry.Breadcrumb
import io.sentry.Hint
import io.sentry.SentryEvent
import io.sentry.SentryLogEvent
import io.sentry.SentryLogEventAttributeValue
import io.sentry.protocol.Contexts
import io.sentry.protocol.SentryTransaction

/**
 * 遥测客户端本地脱敏器（纯 Kotlin，可在 JVM 直接单测）。
 *
 * 覆盖 `beforeSend`、`beforeBreadcrumb`、`beforeSendLog`、`beforeSendTransaction` 四条出口，
 * 文本与键名脱敏底层统一委托 [UnifiedRedactor]（[RedactionProfile.EXTERNAL_TELEMETRY]），
 * 在任何事件离开设备前清除动态密码明文与全部敏感字段：
 * UID、角色昵称、兑换码、CDK / Token / 密码 / Authorization / SMTP 凭证与邮箱、解锁 PIN、
 * 原始 OCR、设备地址/IP/adb、本地绝对路径与 URL 凭证。
 */
object TelemetryScrubber {

    const val REDACTED_UID = UnifiedRedactor.REDACTED_UID
    const val REDACTED_NAME = UnifiedRedactor.REDACTED_NAME
    const val REDACTED_CODE = UnifiedRedactor.REDACTED_CODE
    const val REDACTED_SECRET = UnifiedRedactor.REDACTED_SECRET
    const val REDACTED_EMAIL = UnifiedRedactor.REDACTED_EMAIL
    const val REDACTED_PIN = UnifiedRedactor.REDACTED_PIN
    const val REDACTED_PATH = UnifiedRedactor.REDACTED_PATH
    const val REDACTED_CRED = UnifiedRedactor.REDACTED_CRED

    private const val MAX_RECURSION_DEPTH = 6

    fun isSensitiveKey(key: String): Boolean =
        UnifiedRedactor.isSensitiveKey(key, profile = RedactionProfile.EXTERNAL_TELEMETRY, emptyIsForbidden = false)

    fun redactionForKey(key: String): String =
        UnifiedRedactor.redactionForKey(key)

    /**
     * 对纯文本执行动态密钥掩码与统一外发脱敏（[RedactionProfile.EXTERNAL_TELEMETRY]）。
     * 幂等：对已脱敏字符串再次调用不会破坏占位符。
     */
    fun scrubText(input: String, dynamicSecrets: Collection<String> = emptyList()): String =
        UnifiedRedactor.redactText(
            input = input,
            profile = RedactionProfile.EXTERNAL_TELEMETRY,
            dynamicSecrets = dynamicSecrets,
            dynamicSecretMask = SECRET_MASK,
        )

    /** 兜底清空 Hint 中的截图、视图树、ANR 线程转储、Raw Tombstone 与所有附件，从传输边界保证零附件（NET-01） */
    fun stripAttachments(hint: Hint) {
        hint.screenshot = null
        hint.viewHierarchy = null
        hint.threadDump = null
        hint.tombstone = null
        hint.clearAttachments()
    }

    /**
     * 按二级开关净化 Hint 附件：
     * - 始终清空 Sentry SDK 自动截屏（未涂黑 UID）、视图树、ANR 线程转储与 Raw Tombstone 独立字段；
     * - `allowMaskedSnapshot == false`（默认）：调用 [stripAttachments] 清空全部附件；
     * - `allowMaskedSnapshot == true`：仅允许保留最多 1 份故障涂黑单图 `masked_error_snapshot.jpg`
     *   （`image/jpeg` 且 `<= maxSnapshotBytes`）；运行期单图采样已走独立通道 3。
     */
    fun sanitizeAttachments(
        hint: Hint,
        allowMaskedSnapshot: Boolean,
        maxSnapshotBytes: Int = RunDiagnosticsStore.MAX_SCREENSHOT_BYTES,
    ) {
        if (!allowMaskedSnapshot) {
            stripAttachments(hint)
            return
        }
        hint.screenshot = null
        hint.viewHierarchy = null
        hint.threadDump = null
        hint.tombstone = null
        val allowed = hint.attachments.firstOrNull { attachment ->
            val bytes = attachment.bytes
            if (bytes == null || bytes.isEmpty()) return@firstOrNull false
            attachment.filename == RunDiagnosticsStore.MASKED_ATTACHMENT_FILENAME &&
                attachment.contentType.equals("image/jpeg", ignoreCase = true) &&
                bytes.size <= maxSnapshotBytes
        }
        hint.clearAttachments()
        if (allowed != null) {
            hint.addAttachment(allowed)
        }
    }

    fun scrubEvent(event: SentryEvent, dynamicSecrets: Collection<String> = emptyList()): SentryEvent {
        val secrets = SecretRedaction.redactable(dynamicSecrets)
        event.serverName = null

        event.message?.let { msg ->
            msg.formatted = msg.formatted?.let { scrubText(it, secrets) }
            msg.message = msg.message?.let { scrubText(it, secrets) }
            msg.params = msg.params?.map { scrubText(it, secrets) }
        }
        event.transaction = event.transaction?.let { scrubText(it, secrets) }
        event.logger = event.logger?.let { scrubText(it, secrets) }
        event.fingerprints = event.fingerprints?.map { scrubText(it, secrets) }

        event.user?.let { user ->
            // 仅保留匿名哈希 user.id，剥离一切潜在 PII 字段
            user.email = null
            user.username = null
            user.ipAddress = null
            @Suppress("DEPRECATION")
            user.name = null
            user.data = null
        }

        event.exceptions?.forEach { ex ->
            ex.value = ex.value?.let { scrubText(it, secrets) }
            ex.stacktrace?.frames?.forEach { frame ->
                frame.absPath = frame.absPath?.let { scrubText(it, secrets) }
                frame.filename = frame.filename?.let { scrubText(it, secrets) }
                frame.vars?.let { vars ->
                    val cleaned = LinkedHashMap<String, Any>(vars.size)
                    vars.forEach { (k, v) ->
                        scrubValue(k, v, secrets, 0)?.let { cleaned[k] = it }
                    }
                    frame.vars = cleaned
                }
            }
        }

        event.tags?.toMap()?.forEach { (k, v) ->
            val cleaned = if (isSensitiveKey(k)) redactionForKey(k) else scrubText(v, secrets)
            event.setTag(k, cleaned)
        }

        event.extras?.toMap()?.forEach { (k, v) ->
            val cleaned = scrubValue(k, v, secrets, 0)
            if (cleaned != null) {
                event.setExtra(k, cleaned)
            }
        }

        scrubContexts(event.contexts, secrets)

        event.breadcrumbs?.forEach { scrubBreadcrumb(it, secrets) }

        event.request?.let { req ->
            req.url = req.url?.let { scrubText(it, secrets) }
            req.queryString = req.queryString?.let { scrubText(it, secrets) }
            req.cookies = null
            req.headers = req.headers?.mapValues { (k, v) ->
                if (isSensitiveKey(k)) redactionForKey(k) else scrubText(v, secrets)
            }
            req.envs = req.envs?.mapValues { (k, v) ->
                if (isSensitiveKey(k)) redactionForKey(k) else scrubText(v, secrets)
            }
            req.data = scrubValue(null, req.data, secrets, 0)
        }

        return event
    }

    fun scrubBreadcrumb(breadcrumb: Breadcrumb, dynamicSecrets: Collection<String> = emptyList()): Breadcrumb {
        val secrets = SecretRedaction.redactable(dynamicSecrets)
        breadcrumb.message = breadcrumb.message?.let { scrubText(it, secrets) }
        breadcrumb.category = breadcrumb.category?.let { scrubText(it, secrets) }
        val snapshot = breadcrumb.data.toMap()
        snapshot.forEach { (k, v) ->
            val cleaned = scrubValue(k, v, secrets, 0)
            if (cleaned != null) {
                breadcrumb.setData(k, cleaned)
            } else {
                breadcrumb.removeData(k)
            }
        }
        return breadcrumb
    }

    fun scrubLogEvent(logEvent: SentryLogEvent, dynamicSecrets: Collection<String> = emptyList()): SentryLogEvent {
        val secrets = SecretRedaction.redactable(dynamicSecrets)
        logEvent.body = scrubText(logEvent.body, secrets)
        logEvent.attributes?.entries?.toList()?.forEach { (k, attr) ->
            if (isSensitiveKey(k)) {
                logEvent.setAttribute(k, SentryLogEventAttributeValue("string", redactionForKey(k)))
            } else if (attr.value is String) {
                logEvent.setAttribute(
                    k,
                    SentryLogEventAttributeValue(attr.type, scrubText(attr.value as String, secrets)),
                )
            }
        }
        return logEvent
    }

    fun scrubTransaction(tx: SentryTransaction, dynamicSecrets: Collection<String> = emptyList()): SentryTransaction {
        val secrets = SecretRedaction.redactable(dynamicSecrets)
        tx.serverName = null
        tx.user?.let { user ->
            user.email = null
            user.username = null
            user.ipAddress = null
            @Suppress("DEPRECATION")
            user.name = null
            user.data = null
        }
        tx.tags?.toMap()?.forEach { (k, v) ->
            tx.setTag(k, if (isSensitiveKey(k)) redactionForKey(k) else scrubText(v, secrets))
        }
        tx.extras?.toMap()?.forEach { (k, v) ->
            scrubValue(k, v, secrets, 0)?.let { tx.setExtra(k, it) }
        }
        scrubContexts(tx.contexts, secrets)
        tx.breadcrumbs?.forEach { scrubBreadcrumb(it, secrets) }
        return tx
    }

    private fun scrubContexts(contexts: Contexts, secrets: List<String>) {
        contexts.entrySet().toList().forEach { (key, value) ->
            // 仅改写普通 Map 上下文；保留 Sentry 内置强类型 Context（trace / app / os / device / runtime）结构
            if (value is Map<*, *>) {
                val cleaned = LinkedHashMap<String, Any>(value.size)
                value.forEach { (k, v) ->
                    val kStr = k?.toString() ?: return@forEach
                    scrubValue(kStr, v, secrets, 1)?.let { cleaned[kStr] = it }
                }
                contexts.put(key, cleaned)
            }
        }
    }

    private fun scrubValue(key: String?, value: Any?, secrets: List<String>, depth: Int): Any? {
        if (value == null) return null
        if (key != null && isSensitiveKey(key)) return redactionForKey(key)
        if (depth >= MAX_RECURSION_DEPTH) {
            return if (value is String) scrubText(value, secrets) else value.toString().let { scrubText(it, secrets) }
        }
        return when (value) {
            is String -> scrubText(value, secrets)
            is Number, is Boolean -> value
            is Map<*, *> -> {
                val out = LinkedHashMap<String, Any>(value.size)
                value.forEach { (k, v) ->
                    val kStr = k?.toString() ?: return@forEach
                    scrubValue(kStr, v, secrets, depth + 1)?.let { out[kStr] = it }
                }
                out
            }
            is Collection<*> -> value.mapNotNull { scrubValue(null, it, secrets, depth + 1) }
            is Array<*> -> value.mapNotNull { scrubValue(null, it, secrets, depth + 1) }
            else -> scrubText(value.toString(), secrets)
        }
    }
}
