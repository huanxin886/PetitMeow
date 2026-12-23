package io.github.huanxin886.petitmeow.core.logging

import kotlinx.serialization.Serializable
import java.security.SecureRandom
import java.util.Random

/**
 * 跨模块统一不可变关联上下文（纯 Kotlin，零 Android 依赖）。
 *
 * 供 Phase U1 跨端结构化日志、Phase U2 遥测耗时追踪与 Phase U6 跨端 Trace/Span 共享同一关联标识口径，
 * 避免各模块重复定义零散的 session / execution / task / span 上下文字段。
 */
@Serializable
data class TraceContext(
    val appSessionId: String = OBSERVABILITY_UNKNOWN,
    val executionId: String? = null,
    val taskName: String? = null,
    val taskInstanceId: String? = null,
    val taskAttempt: Int? = null,
    val roundIndex: Int = UNSET_ROUND_INDEX,
    val opStage: String? = null,
    val traceId: String? = null,
    val spanId: String? = null,
    val errorCode: String? = null,
) {
    fun withTask(
        taskName: String?,
        taskInstanceId: String? = this.taskInstanceId,
        taskAttempt: Int? = this.taskAttempt,
    ): TraceContext = copy(
        taskName = taskName,
        taskInstanceId = taskInstanceId,
        taskAttempt = taskAttempt,
    )

    fun withStage(
        opStage: String?,
        roundIndex: Int = this.roundIndex,
    ): TraceContext = copy(
        opStage = opStage,
        roundIndex = roundIndex,
    )

    fun withSpan(
        traceId: String? = this.traceId,
        spanId: String? = this.spanId,
    ): TraceContext = copy(
        traceId = traceId,
        spanId = spanId,
    )

    fun withError(errorCode: String?): TraceContext = copy(errorCode = errorCode)

    companion object {
        const val UNSET_ROUND_INDEX: Int = -1
        const val TRACE_ID_HEX_LENGTH: Int = 32
        const val SPAN_ID_HEX_LENGTH: Int = 16
        const val DEFAULT_SHORT_TRACE_LENGTH: Int = 12

        val EMPTY: TraceContext = TraceContext()

        private val HEX_DIGITS = "0123456789abcdef".toCharArray()
        private val secureRandom = SecureRandom()

        /**
         * 纯本地生成 32 位小写十六进制 Trace ID（128 bit，符合 W3C Trace Context 非全零约束；
         * 零联网、不依赖 Sentry）。测试可传入确定性 [Random] 验证可重现生成。
         */
        fun generateTraceId(random: Random = secureRandom): String =
            generateNonZeroHex(byteCount = TRACE_ID_HEX_LENGTH / 2, random = random)

        /**
         * 纯本地生成 16 位小写十六进制 Span ID（64 bit，非全零；零联网、不依赖 Sentry）。
         */
        fun generateSpanId(random: Random = secureRandom): String =
            generateNonZeroHex(byteCount = SPAN_ID_HEX_LENGTH / 2, random = random)

        /**
         * 严格校验并归一化十六进制标识（对齐 C++ `sanitize_hex_id`）：
         * - 仅允许 ASCII `[0-9a-fA-F]` 并转为小写，拒绝空白夹杂、控制字符与非 hex 注入；
         * - 拒绝空串、越界长度及全零非法 Trace/Span ID。
         */
        fun sanitizeHexId(
            raw: String?,
            maxLength: Int = TRACE_ID_HEX_LENGTH,
            minLength: Int = 1,
        ): String? {
            if (raw == null || maxLength <= 0 || minLength <= 0 || minLength > maxLength) return null
            val trimmed = raw.trim()
            if (trimmed.length !in minLength..maxLength) return null
            val out = CharArray(trimmed.length)
            var allZero = true
            for (i in trimmed.indices) {
                val c = trimmed[i]
                val normalized = when (c) {
                    in '0'..'9' -> c
                    in 'a'..'f' -> c
                    in 'A'..'F' -> (c.code + 32).toChar()
                    else -> return null
                }
                if (normalized != '0') allZero = false
                out[i] = normalized
            }
            if (allZero) return null
            return String(out)
        }

        /** 校验并归一化 32 位小写 hex `traceId`；不合法时返回 null。 */
        fun sanitizeTraceId(raw: String?): String? =
            sanitizeHexId(raw, maxLength = TRACE_ID_HEX_LENGTH, minLength = TRACE_ID_HEX_LENGTH)

        /** 校验并归一化 16 位小写 hex `spanId`；不合法时返回 null。 */
        fun sanitizeSpanId(raw: String?): String? =
            sanitizeHexId(raw, maxLength = SPAN_ID_HEX_LENGTH, minLength = SPAN_ID_HEX_LENGTH)

        /** 提取用于 UI 简洁展示的短 Trace 码（前 8–12 位小写 hex）。 */
        fun shortTraceId(traceId: String?, length: Int = DEFAULT_SHORT_TRACE_LENGTH): String? {
            val clean = sanitizeTraceId(traceId) ?: return null
            return clean.take(length.coerceIn(8, DEFAULT_SHORT_TRACE_LENGTH))
        }

        private fun generateNonZeroHex(byteCount: Int, random: Random): String {
            val bytes = ByteArray(byteCount)
            var attempts = 0
            while (attempts < 4) {
                random.nextBytes(bytes)
                if (bytes.any { it.toInt() != 0 }) break
                attempts++
            }
            if (bytes.all { it.toInt() == 0 }) {
                bytes[bytes.lastIndex] = 1
            }
            val out = CharArray(byteCount * 2)
            for (i in bytes.indices) {
                val v = bytes[i].toInt() and 0xFF
                out[i * 2] = HEX_DIGITS[v ushr 4]
                out[i * 2 + 1] = HEX_DIGITS[v and 0x0F]
            }
            return String(out)
        }
    }
}
