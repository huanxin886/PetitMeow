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
 * 统一文本与事件脱敏入口（向后兼容 v1 调用方，底层委托 [ObservabilityRedactor] 覆盖 UID、密钥、锁屏凭据、
 * Shizuku token、原始 OCR 字段与设备连接地址）。
 */
object LogRedactor {
    fun redactText(input: String, dynamicSecrets: Collection<String> = emptyList()): String =
        ObservabilityRedactor.redactText(input, dynamicSecrets)

    fun redactEvent(event: LogEvent, dynamicSecrets: Collection<String> = emptyList()): LogEvent = event.copy(
        message = redactText(event.message, dynamicSecrets),
        extraJson = redactText(event.extraJson, dynamicSecrets),
    )
}
