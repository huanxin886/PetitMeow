package com.aliothmoon.maafw.notification

import kotlinx.coroutines.flow.MutableSharedFlow
import kotlinx.coroutines.flow.MutableStateFlow
import kotlinx.coroutines.flow.SharedFlow
import kotlinx.coroutines.flow.StateFlow
import kotlinx.coroutines.flow.asSharedFlow
import kotlinx.coroutines.flow.asStateFlow
import java.util.concurrent.atomic.AtomicLong

/**
 * R5 (#1082): 跨渠道统一投递证据语义，区分完全受理、部分分段受理、未知结果与明确失败。
 */
sealed interface DeliveryEvidence {
    data object Accepted : DeliveryEvidence
    data class Partial(val acceptedSegments: Int, val totalSegments: Int) : DeliveryEvidence
    data object Unknown : DeliveryEvidence
    data class Failed(val reasonCode: String) : DeliveryEvidence
}

/**
 * R1 (#1065): 自动投递细粒度门控。
 *
 * 在获取 token 之前、首次发包之前、以及每一个分段/降级重试发送之前都必须重新调用，
 * 一旦用户在途撤销权限、修改凭据或暂停自动推送，立即中止且不再发起后续网络请求。
 */
fun interface NotificationDeliveryGuard {
    suspend fun canDeliver(segmentIndex: Int): Boolean

    suspend fun canDeliver(): Boolean = canDeliver(0)
}

/**
 * R2 (#1066): 各通知策略的独立单调修订号。
 *
 * 任一策略开关或间隔变更时，对应修订号递增；定时任务在查询统计前后均校验
 * `(executionId, activeTask, policyRevision)`，任何一项失配即丢弃本次过时汇报。
 */
data class NotificationPolicyRevisions(
    val noCatchRev: Long = 0L,
    val radiantRev: Long = 0L,
    val progressRev: Long = 0L,
    val woodcuttingRev: Long = 0L,
    val bazaarRev: Long = 0L,
    val starOrderRev: Long = 0L,
    val unifiedPolicyRev: Long = 0L,
)

class NotificationPolicyRevisionStore {
    private val _state = MutableStateFlow(NotificationPolicyRevisions())
    val state: StateFlow<NotificationPolicyRevisions> = _state.asStateFlow()

    val current: NotificationPolicyRevisions get() = _state.value

    fun bumpNoCatch(): Long = update { it.copy(noCatchRev = it.noCatchRev + 1) }.noCatchRev
    fun bumpRadiant(): Long = update { it.copy(radiantRev = it.radiantRev + 1) }.radiantRev
    fun bumpProgress(): Long = update { it.copy(progressRev = it.progressRev + 1) }.progressRev
    fun bumpWoodcutting(): Long = update { it.copy(woodcuttingRev = it.woodcuttingRev + 1) }.woodcuttingRev
    fun bumpBazaar(): Long = update { it.copy(bazaarRev = it.bazaarRev + 1) }.bazaarRev
    fun bumpStarOrder(): Long = update { it.copy(starOrderRev = it.starOrderRev + 1) }.starOrderRev
    fun bumpUnifiedPolicy(): Long = update { it.copy(unifiedPolicyRev = it.unifiedPolicyRev + 1) }.unifiedPolicyRev

    /** 对比前后 [NotificationSettings]，自动递增发生变更的策略修订号。 */
    fun syncFromSettings(previous: NotificationSettings, next: NotificationSettings) {
        if (previous.noCatchNotifyEnabled != next.noCatchNotifyEnabled) bumpNoCatch()
        if (previous.radiantCatchNotifyEnabled != next.radiantCatchNotifyEnabled) bumpRadiant()
        if (previous.progressNotifyEnabled != next.progressNotifyEnabled ||
            previous.progressNotifyIntervalMinutes != next.progressNotifyIntervalMinutes
        ) {
            bumpProgress()
        }
        if (previous.woodcuttingIntervalNotifyEnabled != next.woodcuttingIntervalNotifyEnabled ||
            previous.woodcuttingIntervalMinutes != next.woodcuttingIntervalMinutes
        ) {
            bumpWoodcutting()
        }
        if (previous.bazaarFishingIntervalNotifyEnabled != next.bazaarFishingIntervalNotifyEnabled ||
            previous.bazaarFishingIntervalMinutes != next.bazaarFishingIntervalMinutes
        ) {
            bumpBazaar()
        }
        if (previous.starOrderReminderEnabled != next.starOrderReminderEnabled ||
            previous.starOrderExternalNotifyEnabled != next.starOrderExternalNotifyEnabled ||
            previous.starOrderFishingAutoCheckEnabled != next.starOrderFishingAutoCheckEnabled ||
            previous.starOrderMinBaseReward != next.starOrderMinBaseReward ||
            previous.starOrderQuietEnabled != next.starOrderQuietEnabled ||
            previous.starOrderQuietPeriods != next.starOrderQuietPeriods
        ) {
            bumpStarOrder()
        }
        if (previous.unifiedPolicyJson != next.unifiedPolicyJson ||
            previous.sendOnStart != next.sendOnStart ||
            previous.externalAlertPushEnabled != next.externalAlertPushEnabled ||
            previous.externalTimeLimitPushEnabled != next.externalTimeLimitPushEnabled ||
            previous.brandPrefix != next.brandPrefix ||
            previous.templatePreset != next.templatePreset ||
            previous.customTitleTemplate != next.customTitleTemplate ||
            previous.customBodyTemplate != next.customBodyTemplate
        ) {
            bumpUnifiedPolicy()
        }
    }

    private fun update(transform: (NotificationPolicyRevisions) -> NotificationPolicyRevisions): NotificationPolicyRevisions {
        synchronized(this) {
            val next = transform(_state.value)
            _state.value = next
            return next
        }
    }
}

/**
 * R4 (#1076): 手动测试回执追踪器。
 *
 * - 仅保存按 `providerId` 索引的纯元数据（代数 `generation`、时间戳、投递证据），绝不存任何凭据或摘要；
 * - 编辑任何渠道配置/凭据/绑定字段时吊销对应渠道的回执槽位；把字段改回旧值也不会恢复已吊销的回执；
 * - 只有新发起一次手动测试并收到结果时才生成新回执；自动推送永不覆写手动测试回执。
 */
data class ManualTestReceipt(
    val providerId: String,
    val generation: Long,
    val timestampMs: Long,
    val evidence: DeliveryEvidence,
)

class ManualTestReceiptTracker(
    private val clock: () -> Long = System::currentTimeMillis,
) {
    private val generationSeq = AtomicLong(0L)
    private val activeSlotGen = LinkedHashMap<String, Long>()
    private val receipts = LinkedHashMap<String, ManualTestReceipt>()
    private val _state = MutableStateFlow<Map<String, ManualTestReceipt>>(emptyMap())
    val state: StateFlow<Map<String, ManualTestReceipt>> = _state.asStateFlow()

    /** 开启一轮新的手动测试请求，返回唯一单调代数；仅匹配当前代数的回执允许写入。 */
    fun beginManualTest(providerIds: Collection<String>): Long = synchronized(this) {
        val gen = generationSeq.incrementAndGet()
        for (id in providerIds) {
            activeSlotGen[id] = gen
        }
        gen
    }

    /** 记录手动测试回执；若中途该渠道配置被编辑吊销或已被更新一轮测试顶替，静默忽略。 */
    fun recordManualTestResult(
        providerId: String,
        generation: Long,
        evidence: DeliveryEvidence,
    ): Boolean = synchronized(this) {
        if (activeSlotGen[providerId] != generation) return false
        receipts[providerId] = ManualTestReceipt(
            providerId = providerId,
            generation = generation,
            timestampMs = clock(),
            evidence = evidence,
        )
        _state.value = receipts.toMap()
        true
    }

    /** 编辑渠道凭据、绑定或投递字段时立即吊销回执槽位（恢复原值不会重新生效）。 */
    fun revoke(providerId: String) = synchronized(this) {
        activeSlotGen.remove(providerId)
        if (receipts.remove(providerId) != null) {
            _state.value = receipts.toMap()
        }
    }

    /** 当设置发生变更时，自动吊销所有投递指纹发生变化的渠道回执。 */
    fun revokeChangedProviders(
        previous: NotificationSettings,
        next: NotificationSettings,
        providerIds: Collection<String>,
        secretFingerprintProvider: ((String) -> String)? = null,
    ) {
        for (id in providerIds) {
            val prevFp = NotificationRunPermit.destinationFingerprint(id, previous, secretFingerprintProvider)
            val nextFp = NotificationRunPermit.destinationFingerprint(id, next, secretFingerprintProvider)
            if (prevFp != nextFp) {
                revoke(id)
            }
        }
    }

    fun receiptFor(providerId: String): ManualTestReceipt? = synchronized(this) { receipts[providerId] }
}

/** 运行期 C++ Agent 发出的结构化通知事件（经 `LiveRunMetricsBus` 路由）。 */
sealed interface NotificationRuntimeEvent {
    data class NoCatchAlert(
        val task: String,
        val mode: String,
        val active: Boolean,
        val cycle: Int,
        val elapsedSeconds: Int,
    ) : NotificationRuntimeEvent

    data class RadiantCatch(
        val task: String,
        val mode: String,
        val fishName: String,
        val castIndex: Int,
    ) : NotificationRuntimeEvent

    data class WoodcuttingProgress(
        val task: String,
        val count: Int,
        val unit: String,
    ) : NotificationRuntimeEvent
}

object NotificationRuntimeEventBus {
    private val _events = MutableSharedFlow<NotificationRuntimeEvent>(extraBufferCapacity = 64)
    val events: SharedFlow<NotificationRuntimeEvent> = _events.asSharedFlow()

    fun emit(event: NotificationRuntimeEvent) {
        _events.tryEmit(event)
    }
}
