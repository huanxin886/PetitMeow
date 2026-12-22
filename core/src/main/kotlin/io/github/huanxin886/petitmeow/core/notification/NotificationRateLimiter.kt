package io.github.huanxin886.petitmeow.core.notification

import java.time.ZoneId

/** 通知被抑制的原因枚举，便于审计、排障与单测精确断言。 */
enum class SuppressionReason {
    TASK_FILTERED,
    CHANNEL_DISABLED,
    CHANNEL_EVENT_UNSUBSCRIBED,
    CHANNEL_TASK_FILTERED,
    QUIET_HOURS,
    DUPLICATE_TTL,
    EVENT_THROTTLED,
    CHANNEL_THROTTLED,
    COALESCED_PENDING,
}

/** 统一限流/去重/过滤裁决结果。 */
sealed interface DispatchDecision {
    /** 放行投递；若来自高频合并窗口，`coalescedCount` 记录合并条数。 */
    data class Allow(val coalescedCount: Int = 1) : DispatchDecision

    /** 抑制投递，明确返回抑制原因与建议重试冷却毫秒数。 */
    data class Suppressed(
        val reason: SuppressionReason,
        val retryAfterMs: Long = 0L,
    ) : DispatchDecision

    /** 已合入高频合并窗口，等待 [flushAtMs] 到达后通过 `drainReadyCoalesced` 统一发出。 */
    data class Coalesced(
        val groupKey: String,
        val pendingCount: Int,
        val flushAtMs: Long,
    ) : DispatchDecision
}

/** 高频合并窗口到期后产出的合并批次。 */
data class CoalescedBatch(
    val groupKey: String,
    val events: List<TaskNotificationEvent>,
    val mergedEvent: TaskNotificationEvent,
)

/**
 * 纯 Kotlin 通知统一裁决器（注入时钟，零协程副作用，线程安全）：
 *
 * 1. 全局裁决 [evaluateGlobal]：任务白/黑名单过滤 -> 全局免打扰（含 `ERROR` 穿透）->
 *    有界 TTL 去重（默认上限 512，替代无界 `emittedNoCatchKeys`）->
 *    高频事件合并窗口 -> 单 `(eventType, taskId)` 最小通知间隔；
 * 2. 渠道级裁决 [evaluateChannel]：单渠道启停/事件订阅/任务过滤覆写 -> 单渠道最小通知间隔。
 */
class NotificationRateLimiter(
    private val clock: () -> Long = System::currentTimeMillis,
    private val zoneId: () -> ZoneId = ZoneId::systemDefault,
    private val onOverflow: ((String) -> Unit)? = null,
) {
    private val lock = Any()

    /** 插入有序的有界去重表：`dedupKey -> recordedEpochMs`。 */
    private val dedupEntries = LinkedHashMap<String, Long>()

    /** 单 `(eventType, taskId)` 最近放行时间戳（有界防泄漏）。 */
    private val eventLastSentMs = LinkedHashMap<String, Long>()

    /** 单渠道最近放行时间戳（有界防泄漏）。 */
    private val channelLastSentMs = LinkedHashMap<String, Long>()

    /** 高频合并待发桶：`groupKey -> PendingCoalesceBucket`。 */
    private val coalesceBuckets = LinkedHashMap<String, PendingCoalesceBucket>()

    private data class PendingCoalesceBucket(
        val groupKey: String,
        val executionId: String,
        val openedAtMs: Long,
        val flushAtMs: Long,
        val events: MutableList<TaskNotificationEvent>,
    )

    /**
     * 执行全局级通知策略裁决。
     *
     * `TEST` 事件永远跳过过滤、免打扰、去重、合并与节流，保证手动测试立即可达。
     */
    fun evaluateGlobal(
        event: TaskNotificationEvent,
        policy: UnifiedNotificationPolicyConfig,
        nowMs: Long = clock(),
    ): DispatchDecision {
        if (event.type == NotificationEventType.TEST) {
            return DispatchDecision.Allow(1)
        }
        val effective = policy.normalized()

        // 1. 任务级过滤（白名单/黑名单/业务域）
        if (!effective.taskFilter.matchesEvent(event)) {
            return DispatchDecision.Suppressed(SuppressionReason.TASK_FILTERED)
        }

        // 2. 全局免打扰（支持多段跨午夜与 ERROR 穿透）
        if (effective.quietHours.shouldSuppress(
                severity = event.severity,
                epochMs = nowMs,
                zoneId = zoneId(),
                explicitBypass = event.bypassQuietHours,
            )
        ) {
            return DispatchDecision.Suppressed(SuppressionReason.QUIET_HOURS)
        }

        synchronized(lock) {
            val throttle = effective.throttle

            // 3. 有界 TTL 去重只读校验（含时钟回拨防护；仅在最终 Allow/Coalesced 时写入，避免被 EVENT_THROTTLED 误消耗）
            val dedupKey = event.dedupKey?.trim()?.takeIf(String::isNotEmpty)
            if (dedupKey != null) {
                evictExpiredDedupLocked(nowMs, throttle.dedupTtlMs)
                val existingAt = dedupEntries[dedupKey]
                if (existingAt != null) {
                    val elapsed = nowMs - existingAt
                    if (elapsed in 0L until throttle.dedupTtlMs) {
                        val remaining = (throttle.dedupTtlMs - elapsed).coerceAtLeast(0L)
                        return DispatchDecision.Suppressed(SuppressionReason.DUPLICATE_TTL, retryAfterMs = remaining)
                    }
                }
            }

            // 4. 高频合并窗口（仅当显式开启窗口且事件带 coalesceGroupKey 时触发）
            val groupKey = event.coalesceGroupKey?.trim()?.takeIf(String::isNotEmpty)
            if (throttle.coalesceWindowMs > 0L && groupKey != null) {
                if (dedupKey != null) {
                    recordDedupLocked(dedupKey, nowMs, throttle.maxDedupEntries)
                }
                val existing = coalesceBuckets[groupKey]
                if (existing != null) {
                    if (existing.events.size < MAX_EVENTS_PER_BUCKET) {
                        existing.events.add(event)
                    } else {
                        // 超出单桶事件容量时覆盖末条并通知告警，保留最新态并避免无界增长
                        existing.events[existing.events.lastIndex] = event
                        onOverflow?.invoke("coalesce bucket '$groupKey' exceeded max events ($MAX_EVENTS_PER_BUCKET)")
                    }
                    return DispatchDecision.Coalesced(
                        groupKey = groupKey,
                        pendingCount = existing.events.size,
                        flushAtMs = existing.flushAtMs,
                    )
                }
                if (coalesceBuckets.size >= MAX_COALESCE_BUCKETS) {
                    val evicted = coalesceBuckets.keys.firstOrNull()
                    if (evicted != null) {
                        coalesceBuckets.remove(evicted)
                        onOverflow?.invoke("coalesce bucket map exceeded max ($MAX_COALESCE_BUCKETS), evicted '$evicted'")
                    }
                }
                val flushAt = nowMs + throttle.coalesceWindowMs
                coalesceBuckets[groupKey] = PendingCoalesceBucket(
                    groupKey = groupKey,
                    executionId = event.executionId,
                    openedAtMs = nowMs,
                    flushAtMs = flushAt,
                    events = mutableListOf(event),
                )
                return DispatchDecision.Coalesced(
                    groupKey = groupKey,
                    pendingCount = 1,
                    flushAtMs = flushAt,
                )
            }

            // 5. 单 (eventType, taskId) 最小通知间隔
            if (throttle.minIntervalMs > 0L) {
                val intervalKey = eventIntervalKey(event)
                val lastAt = eventLastSentMs[intervalKey]
                if (lastAt != null) {
                    val elapsed = nowMs - lastAt
                    if (elapsed in 0L until throttle.minIntervalMs) {
                        return DispatchDecision.Suppressed(
                            reason = SuppressionReason.EVENT_THROTTLED,
                            retryAfterMs = throttle.minIntervalMs - elapsed,
                        )
                    }
                }
                putBoundedLocked(eventLastSentMs, intervalKey, nowMs, MAX_TRACKED_INTERVAL_KEYS)
            }

            // 全部门控通过后才提交去重键，杜绝被后续节流拦截的事件误消耗去重槽
            if (dedupKey != null) {
                recordDedupLocked(dedupKey, nowMs, throttle.maxDedupEntries)
            }
        }

        return DispatchDecision.Allow(1)
    }

    /**
     * 执行单渠道级覆写与单渠道最小间隔裁决。
     *
     * 传 `recordSent = false` 可做只读预检，待 `deliveryGuard` 放行并实际发包后再调用 [recordChannelSent] 提交冷却，
     * 防止 guard 拒收或发送失败误锁死长冷却窗口。
     */
    fun evaluateChannel(
        channelId: String,
        event: TaskNotificationEvent,
        policy: UnifiedNotificationPolicyConfig,
        nowMs: Long = clock(),
        recordSent: Boolean = true,
    ): DispatchDecision {
        if (event.type == NotificationEventType.TEST) {
            return DispatchDecision.Allow(1)
        }
        val effective = policy.normalized()
        val subscription = effective.channelSubscriptions[channelId]
        if (subscription != null) {
            if (!subscription.autoPushEnabled) {
                return DispatchDecision.Suppressed(SuppressionReason.CHANNEL_DISABLED)
            }
            if (subscription.subscribedEvents.isNotEmpty() && event.type !in subscription.subscribedEvents) {
                return DispatchDecision.Suppressed(SuppressionReason.CHANNEL_EVENT_UNSUBSCRIBED)
            }
            val filterOverride = subscription.taskFilterOverride
            if (filterOverride != null && !filterOverride.matchesEvent(event)) {
                return DispatchDecision.Suppressed(SuppressionReason.CHANNEL_TASK_FILTERED)
            }
        }

        val channelMinMs = effective.throttle.channelMinIntervalMs
        if (channelMinMs > 0L) {
            synchronized(lock) {
                val lastAt = channelLastSentMs[channelId]
                if (lastAt != null) {
                    val elapsed = nowMs - lastAt
                    if (elapsed in 0L until channelMinMs) {
                        return DispatchDecision.Suppressed(
                            reason = SuppressionReason.CHANNEL_THROTTLED,
                            retryAfterMs = channelMinMs - elapsed,
                        )
                    }
                }
                if (recordSent) {
                    putBoundedLocked(channelLastSentMs, channelId, nowMs, MAX_TRACKED_CHANNEL_KEYS)
                }
            }
        }

        return DispatchDecision.Allow(1)
    }

    /** 在渠道实际通过 guard 并发包成功后提交单渠道冷却时间戳。 */
    fun recordChannelSent(channelId: String, nowMs: Long = clock()) {
        if (channelId.isBlank()) return
        synchronized(lock) {
            putBoundedLocked(channelLastSentMs, channelId, nowMs, MAX_TRACKED_CHANNEL_KEYS)
        }
    }

    /** 取出已到期的合并批次（可选按 [executionId] 分区，避免跨轮串冲）。 */
    fun drainReadyCoalesced(
        nowMs: Long = clock(),
        executionId: String? = null,
    ): List<CoalescedBatch> = synchronized(lock) {
        if (coalesceBuckets.isEmpty()) return emptyList()
        val readyKeys = coalesceBuckets.values
            .filter { bucket ->
                nowMs >= bucket.flushAtMs && (executionId == null || bucket.executionId == executionId)
            }
            .map { it.groupKey }
        readyKeys.mapNotNull { key ->
            coalesceBuckets.remove(key)?.let { bucket ->
                buildCoalescedBatch(bucket, nowMs)
            }
        }
    }

    /** 强制冲刷待发合并批次（可选按 [executionId] 分区，确保任务结束收尾只冲刷本轮事件）。 */
    fun flushAllCoalesced(
        nowMs: Long = clock(),
        executionId: String? = null,
    ): List<CoalescedBatch> = synchronized(lock) {
        if (coalesceBuckets.isEmpty()) return emptyList()
        if (executionId == null) {
            val snapshot = coalesceBuckets.values.toList()
            coalesceBuckets.clear()
            return snapshot.map { bucket -> buildCoalescedBatch(bucket, nowMs) }
        }
        val keys = coalesceBuckets.values
            .filter { it.executionId == executionId }
            .map { it.groupKey }
        keys.mapNotNull { key ->
            coalesceBuckets.remove(key)?.let { bucket ->
                buildCoalescedBatch(bucket, nowMs)
            }
        }
    }

    /** 返回最近一个待发合并桶的到期时间戳（可选按 [executionId] 分区）；无待发桶时返回 null。 */
    fun nextCoalesceFlushAtMs(executionId: String? = null): Long? = synchronized(lock) {
        coalesceBuckets.values
            .filter { executionId == null || it.executionId == executionId }
            .minOfOrNull { it.flushAtMs }
    }

    /** 仅用于诊断与单测观测：当前有界去重表大小。 */
    fun dedupEntryCount(): Int = synchronized(lock) { dedupEntries.size }

    fun reset() {
        synchronized(lock) {
            dedupEntries.clear()
            eventLastSentMs.clear()
            channelLastSentMs.clear()
            coalesceBuckets.clear()
        }
    }

    private fun buildCoalescedBatch(bucket: PendingCoalesceBucket, nowMs: Long): CoalescedBatch {
        val events = bucket.events.toList()
        val latest = events.last()
        val merged = if (events.size == 1) {
            latest.copy(
                timestampMs = maxOf(latest.timestampMs, nowMs),
                coalesceGroupKey = null,
            )
        } else {
            val highestSeverity = events.maxByOrNull { severityRank(it.severity) }?.severity ?: latest.severity
            val summaries = events.mapNotNull { it.summary.trim().takeIf(String::isNotEmpty) }
            val mergedSummary = if (summaries.size <= 3) {
                summaries.joinToString(" | ")
            } else {
                summaries.take(3).joinToString(" | ") + " (+${summaries.size - 3})"
            }
            val mergedSection = DomainSection.ListBlock(
                id = "coalesced_${bucket.groupKey}",
                title = latest.title.ifBlank { latest.type.wireName },
                items = summaries.take(MAX_COALESCED_LIST_ITEMS),
                icon = latest.type.badgeEmoji,
            )
            latest.copy(
                severity = highestSeverity,
                summary = mergedSummary.ifBlank { latest.summary },
                sections = latest.sections + mergedSection,
                timestampMs = maxOf(latest.timestampMs, nowMs),
                coalesceGroupKey = null,
            )
        }
        return CoalescedBatch(
            groupKey = bucket.groupKey,
            events = events,
            mergedEvent = merged,
        )
    }

    private fun evictExpiredDedupLocked(nowMs: Long, ttlMs: Long) {
        if (dedupEntries.isEmpty()) return
        val iter = dedupEntries.entries.iterator()
        while (iter.hasNext()) {
            val entry = iter.next()
            val elapsed = nowMs - entry.value
            if (elapsed < 0L || elapsed >= ttlMs) {
                iter.remove()
            }
        }
    }

    private fun recordDedupLocked(key: String, nowMs: Long, maxEntries: Int) {
        dedupEntries.remove(key)
        while (dedupEntries.size >= maxEntries) {
            val eldest = dedupEntries.keys.firstOrNull() ?: break
            dedupEntries.remove(eldest)
        }
        dedupEntries[key] = nowMs
    }

    private fun putBoundedLocked(map: LinkedHashMap<String, Long>, key: String, value: Long, maxSize: Int) {
        map.remove(key)
        while (map.size >= maxSize) {
            val eldest = map.keys.firstOrNull() ?: break
            map.remove(eldest)
        }
        map[key] = value
    }

    private fun eventIntervalKey(event: TaskNotificationEvent): String =
        "${event.type.wireName}|${event.taskRef?.taskId.orEmpty()}"

    private fun severityRank(severity: NotificationSeverity): Int = when (severity) {
        NotificationSeverity.INFO -> 0
        NotificationSeverity.SUCCESS -> 1
        NotificationSeverity.WARNING -> 2
        NotificationSeverity.ERROR -> 3
    }

    companion object {
        private const val MAX_TRACKED_INTERVAL_KEYS = 512
        private const val MAX_TRACKED_CHANNEL_KEYS = 64
        private const val MAX_COALESCE_BUCKETS = 64
        private const val MAX_EVENTS_PER_BUCKET = 32
        private const val MAX_COALESCED_LIST_ITEMS = 12
    }
}
