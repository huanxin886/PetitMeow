package io.github.huanxin886.petitmeow.core.logging

import kotlinx.serialization.Serializable

@Serializable
enum class LogLevel(val severity: Int) {
    TRACE(10),
    DEBUG(20),
    INFO(30),
    WARN(40),
    ERROR(50),
    FATAL(60),
    ;

    companion object {
        fun fromSeverity(value: Int): LogLevel =
            entries.firstOrNull { it.severity == value } ?: INFO
    }
}

@Serializable
data class FrameStageTimings(
    val captureMs: Double = 0.0,
    val cvGateMs: Double = 0.0,
    val inferMs: Double = 0.0,
    val actionMs: Double = 0.0,
) {
    val totalMs: Double
        get() = captureMs + cvGateMs + inferMs + actionMs
}

@Serializable
data class LogEvent(
    val id: Long = 0L,
    val timestampEpochMs: Long,
    val sessionId: String,
    val taskId: String = "",
    val module: String,
    val level: LogLevel,
    val message: String,
    val timings: FrameStageTimings = FrameStageTimings(),
    val configHash: String = "",
    val extraJson: String = "{}",
)

data class LogQueryFilter(
    val sessionId: String? = null,
    val taskId: String? = null,
    val modules: Set<String> = emptySet(),
    val minLevel: LogLevel = LogLevel.TRACE,
    val keyword: String? = null,
    val minTotalFrameMs: Double? = null,
    val fromEpochMs: Long? = null,
    val toEpochMs: Long? = null,
    val limit: Int = 200,
    val offset: Int = 0,
)

/**
 * Scrubs player UIDs, bearer tokens, and secret keys before diagnostic bundle export.
 */
object LogRedactor {
    private val uidLabeledRegex = Regex("""(?i)\b(uid\s*[:=]\s*)(\d{6,12})\b""")
    private val secretRegex = Regex("""(?i)\b(sk-[a-z0-9_-]{12,}|bearer\s+[a-z0-9._-]{12,})\b""")

    fun redactText(input: String): String = input
        .replace(uidLabeledRegex) { "${it.groupValues[1]}[REDACTED_UID]" }
        .replace(secretRegex, "[REDACTED_SECRET]")

    fun redactEvent(event: LogEvent): LogEvent = event.copy(
        message = redactText(event.message),
        extraJson = redactText(event.extraJson),
    )
}
