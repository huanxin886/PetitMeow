package io.github.huanxin886.petitmeow.core.notification

import kotlinx.serialization.Serializable
import kotlinx.serialization.json.Json
import java.time.Instant
import java.time.ZoneId
import java.util.Locale

/** 任务级通知过滤模式：全部通知 / 仅选定任务通知 / 排除选定任务。 */
@Serializable
enum class TaskFilterMode {
    ALL,
    INCLUDE_ONLY,
    EXCLUDE,
}

/**
 * 任务级通知过滤规则：支持按单个任务 ID 与按业务域批量筛选。
 *
 * 判定语义：
 * - `TEST` 事件永远放行，确保测试按钮始终可用；
 * - `ALL` 模式全部放行；
 * - `INCLUDE_ONLY` 模式：单任务事件命中 `taskIds` 或 `domains` 即放行；多任务整轮事件只要包含至少一个命中任务即放行；
 * - `EXCLUDE` 模式：单任务事件命中则拦截；多任务整轮事件仅当所有涉及任务均被排除时才拦截，避免排除 `PetitStartApp` 误杀主业务完成通知。
 */
@Serializable
data class TaskFilterRule(
    val mode: TaskFilterMode = TaskFilterMode.ALL,
    val taskIds: Set<String> = emptySet(),
    val domains: Set<String> = emptySet(),
) {
    private fun normalizedTaskIds(): Set<String> =
        taskIds.asSequence().map { it.trim().lowercase(Locale.ROOT) }.filter(String::isNotEmpty).toSet()

    private fun normalizedDomains(): Set<String> =
        domains.asSequence().map { it.trim().lowercase(Locale.ROOT) }.filter(String::isNotEmpty).toSet()

    fun isTaskSelected(taskRef: TaskRef): Boolean {
        val normIds = normalizedTaskIds()
        val normDomains = normalizedDomains()
        val idLower = taskRef.taskId.trim().lowercase(Locale.ROOT)
        val domainLower = taskRef.domain.trim().lowercase(Locale.ROOT)
        return (idLower.isNotEmpty() && idLower in normIds) ||
            (domainLower.isNotEmpty() && domainLower in normDomains)
    }

    fun matchesTask(taskRef: TaskRef): Boolean = when (mode) {
        TaskFilterMode.ALL -> true
        TaskFilterMode.INCLUDE_ONLY -> isTaskSelected(taskRef)
        TaskFilterMode.EXCLUDE -> !isTaskSelected(taskRef)
    }

    fun matchesEvent(event: TaskNotificationEvent): Boolean {
        if (event.type == NotificationEventType.TEST) return true
        if (mode == TaskFilterMode.ALL) return true
        val candidates = event.allCandidateTasks()
        if (candidates.isEmpty()) {
            // 无任务关联的全局事件（如定时提醒、服务中断）在 EXCLUDE 下默认放行；INCLUDE_ONLY 仅在显式包含对应域时放行
            return when (mode) {
                TaskFilterMode.ALL -> true
                TaskFilterMode.EXCLUDE -> {
                    val implicitDomain = implicitDomainFor(event.type)
                    implicitDomain == null || implicitDomain !in normalizedDomains()
                }
                TaskFilterMode.INCLUDE_ONLY -> {
                    val implicitDomain = implicitDomainFor(event.type)
                    implicitDomain != null && implicitDomain in normalizedDomains()
                }
            }
        }
        return when (mode) {
            TaskFilterMode.ALL -> true
            TaskFilterMode.INCLUDE_ONLY -> candidates.any(::isTaskSelected)
            TaskFilterMode.EXCLUDE -> candidates.any { !isTaskSelected(it) }
        }
    }

    private fun implicitDomainFor(type: NotificationEventType): String? = when (type) {
        NotificationEventType.SCHEDULE_EVENT -> TaskDomains.SCHEDULE
        NotificationEventType.SERVICE_DIED -> TaskDomains.LIFECYCLE
        else -> null
    }
}

/** 统一通知节流、周期汇报间隔、有界 TTL 去重与高频合并窗口配置。 */
@Serializable
data class NotificationThrottleRule(
    /** 同一 `(eventType, taskId)` 最小通知间隔（毫秒）；0 表示不限频，保持旧行为。 */
    val minIntervalMs: Long = 0L,
    /** 单渠道全局最小通知间隔（毫秒）；0 表示不限频。 */
    val channelMinIntervalMs: Long = 0L,
    /** 通用周期进度汇报间隔（分钟，1..1440）。 */
    val progressIntervalMin: Int = DEFAULT_PROGRESS_INTERVAL_MIN,
    /** 有界去重键 TTL（毫秒，默认 10 分钟）。 */
    val dedupTtlMs: Long = DEFAULT_DEDUP_TTL_MS,
    /** 有界去重表最大容量（默认 512，彻底替代无界集合）。 */
    val maxDedupEntries: Int = DEFAULT_MAX_DEDUP_ENTRIES,
    /** 高频事件合并窗口（毫秒，如璀璨鱼/连续采收合并；0 表示即时发送）。 */
    val coalesceWindowMs: Long = 0L,
) {
    fun normalized(): NotificationThrottleRule = copy(
        minIntervalMs = minIntervalMs.coerceIn(0L, MAX_INTERVAL_MS),
        channelMinIntervalMs = channelMinIntervalMs.coerceIn(0L, MAX_INTERVAL_MS),
        progressIntervalMin = progressIntervalMin.coerceIn(MIN_PROGRESS_INTERVAL_MIN, MAX_PROGRESS_INTERVAL_MIN),
        dedupTtlMs = dedupTtlMs.coerceIn(MIN_DEDUP_TTL_MS, MAX_DEDUP_TTL_MS),
        maxDedupEntries = maxDedupEntries.coerceIn(1, MAX_ALLOWED_DEDUP_ENTRIES),
        coalesceWindowMs = coalesceWindowMs.coerceIn(0L, MAX_COALESCE_WINDOW_MS),
    )

    companion object {
        const val DEFAULT_PROGRESS_INTERVAL_MIN: Int = 30
        const val MIN_PROGRESS_INTERVAL_MIN: Int = 1
        const val MAX_PROGRESS_INTERVAL_MIN: Int = 1440
        const val DEFAULT_DEDUP_TTL_MS: Long = 600_000L
        const val MIN_DEDUP_TTL_MS: Long = 1_000L
        const val MAX_DEDUP_TTL_MS: Long = 86_400_000L
        const val DEFAULT_MAX_DEDUP_ENTRIES: Int = 512
        const val MAX_ALLOWED_DEDUP_ENTRIES: Int = 4096
        const val MAX_INTERVAL_MS: Long = 86_400_000L
        const val MAX_COALESCE_WINDOW_MS: Long = 3_600_000L
    }
}

/**
 * 全局免打扰单段时间窗（左闭右开 `[fromHour, untilHour)`，支持跨午夜如 `23-8`）。
 * 语义与既有 `StarOrderQuietPeriod` 完全一致，升级为全通知体系通用原语。
 */
@Serializable
data class QuietPeriod(
    val fromHour: Int,
    val untilHour: Int,
) {
    init {
        require(fromHour in 0..23) { "fromHour must be in 0..23, got $fromHour" }
        require(untilHour in 0..23) { "untilHour must be in 0..23, got $untilHour" }
    }

    fun contains(hour: Int): Boolean {
        if (hour !in 0..23) return false
        return if (fromHour <= untilHour) {
            hour in fromHour until untilHour
        } else {
            hour >= fromHour || hour < untilHour
        }
    }

    fun encode(): String = "$fromHour-$untilHour"

    companion object {
        val DEFAULT_OVERNIGHT: QuietPeriod = QuietPeriod(23, 8)
        const val MAX_PERIODS: Int = 4

        fun parse(token: String): QuietPeriod? {
            val parts = token.trim().split("-")
            if (parts.size != 2) return null
            val from = parts[0].trim().toIntOrNull() ?: return null
            val until = parts[1].trim().toIntOrNull() ?: return null
            if (from !in 0..23 || until !in 0..23) return null
            return QuietPeriod(from, until)
        }

        fun parseList(raw: String, maxPeriods: Int = MAX_PERIODS): List<QuietPeriod> {
            val parsed = raw.split(",")
                .mapNotNull(::parse)
                .take(maxPeriods.coerceAtLeast(1))
            return parsed.ifEmpty { listOf(DEFAULT_OVERNIGHT) }
        }

        fun encodeList(periods: List<QuietPeriod>, maxPeriods: Int = MAX_PERIODS): String =
            periods.take(maxPeriods.coerceAtLeast(1)).joinToString(",") { it.encode() }
    }
}

/** 全局免打扰策略：支持多段跨午夜静默窗口与指定严重度（默认 `ERROR`）穿透。 */
@Serializable
data class QuietHoursPolicy(
    val enabled: Boolean = false,
    val periods: List<QuietPeriod> = listOf(QuietPeriod.DEFAULT_OVERNIGHT),
    val bypassSeverities: Set<NotificationSeverity> = setOf(NotificationSeverity.ERROR),
) {
    fun isQuietHour(hour: Int): Boolean {
        if (!enabled) return false
        return periods.take(QuietPeriod.MAX_PERIODS).any { it.contains(hour) }
    }

    fun isQuietAt(epochMs: Long, zoneId: ZoneId = ZoneId.systemDefault()): Boolean {
        if (!enabled) return false
        val localHour = Instant.ofEpochMilli(epochMs).atZone(zoneId).hour
        return isQuietHour(localHour)
    }

    fun shouldSuppress(
        severity: NotificationSeverity,
        epochMs: Long,
        zoneId: ZoneId = ZoneId.systemDefault(),
        explicitBypass: Boolean = false,
    ): Boolean {
        if (!enabled || explicitBypass) return false
        if (severity in bypassSeverities) return false
        return isQuietAt(epochMs, zoneId)
    }
}

/** 单渠道订阅覆写：支持按渠道控制自动推送、订阅事件子集、任务过滤覆写与模板 ID。 */
@Serializable
data class ChannelSubscription(
    val channelId: String,
    val autoPushEnabled: Boolean = true,
    /** 为空表示继承全局所有已启用的事件类型；非空时仅放行集合内事件。 */
    val subscribedEvents: Set<NotificationEventType> = emptySet(),
    val taskFilterOverride: TaskFilterRule? = null,
    val templateId: String? = null,
)

/** 通用通知模板预设档位。 */
@Serializable
enum class NotificationTemplatePreset(val wireName: String) {
    DEFAULT("default"),
    COMPACT("compact"),
    DETAILED("detailed"),
    CUSTOM("custom");

    companion object {
        fun fromWire(raw: String?): NotificationTemplatePreset {
            val norm = raw?.trim()?.lowercase(Locale.ROOT).orEmpty()
            return entries.firstOrNull { it.wireName == norm } ?: DEFAULT
        }
    }
}

/** 通用任务通知模板配置。 */
@Serializable
data class NotificationTemplateConfig(
    val preset: NotificationTemplatePreset = NotificationTemplatePreset.DEFAULT,
    val brand: String = TaskNotificationTemplateEngine.DEFAULT_BRAND,
    val customTitleTemplate: String = "",
    val customBodyTemplate: String = "",
) {
    fun effectiveBrand(): String =
        brand.trim().take(32).ifEmpty { TaskNotificationTemplateEngine.DEFAULT_BRAND }
}

/**
 * 统一通知策略总配置（纯 JSON 可序列化，所有缺省值严格向后兼容旧行为）。
 */
@Serializable
data class UnifiedNotificationPolicyConfig(
    val schemaVersion: Int = CURRENT_SCHEMA_VERSION,
    val taskFilter: TaskFilterRule = TaskFilterRule(),
    val throttle: NotificationThrottleRule = NotificationThrottleRule(),
    val quietHours: QuietHoursPolicy = QuietHoursPolicy(),
    val channelSubscriptions: Map<String, ChannelSubscription> = emptyMap(),
    val template: NotificationTemplateConfig = NotificationTemplateConfig(),
    /** 启动一轮任务时是否发送 RUN_STARTED 通知（默认关闭，兼容旧行为）。 */
    val sendOnStart: Boolean = false,
    /** 运行期告警（看门狗/风控/过热）是否同步外部推送（默认关闭，仅系统通知，兼容旧行为）。 */
    val externalAlertPushEnabled: Boolean = false,
    /** 达到运行时长上限停止时是否同步外部推送（默认关闭，仅系统通知，兼容旧行为）。 */
    val externalTimeLimitPushEnabled: Boolean = false,
) {
    fun normalized(): UnifiedNotificationPolicyConfig = copy(
        schemaVersion = CURRENT_SCHEMA_VERSION,
        throttle = throttle.normalized(),
        quietHours = quietHours.copy(
            periods = quietHours.periods.take(QuietPeriod.MAX_PERIODS).ifEmpty { listOf(QuietPeriod.DEFAULT_OVERNIGHT) },
        ),
        template = template.copy(brand = template.effectiveBrand()),
    )

    fun toJson(): String = POLICY_JSON.encodeToString(normalized())

    companion object {
        const val CURRENT_SCHEMA_VERSION: Int = 1

        private val POLICY_JSON: Json = Json {
            ignoreUnknownKeys = true
            encodeDefaults = true
            isLenient = true
            coerceInputValues = true
        }

        fun fromJsonOrDefault(raw: String?): UnifiedNotificationPolicyConfig {
            val trimmed = raw?.trim().orEmpty()
            if (trimmed.isEmpty()) return UnifiedNotificationPolicyConfig()
            return runCatching {
                POLICY_JSON.decodeFromString<UnifiedNotificationPolicyConfig>(trimmed).normalized()
            }.getOrDefault(UnifiedNotificationPolicyConfig())
        }
    }
}
