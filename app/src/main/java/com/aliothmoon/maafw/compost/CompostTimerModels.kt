package com.aliothmoon.maafw.compost

import io.github.huanxin886.petitmeow.core.json.AppJson
import kotlinx.serialization.Serializable
import kotlinx.serialization.json.Json
import java.util.UUID

const val COMPOST_TIMER_SCHEMA_VERSION = 1

val CompostTimerJson: Json = AppJson.DefaultEncoded

/**
 * 配肥箱官方配方与校验规则（语义对齐上游 #1545 `BFertilizerTimeCfg`）。
 *
 * - 官方份数档位：2 份，以及 10..75 步进 5（共 15 档）；
 * - 发酵耗时公式：`max(10, bags) * 16` 分钟（2 份与 10 份共享 160 分钟底线，50 份为 800 分钟 / 13h20m，75 份为 1200 分钟 / 20h00m）；
 * - 移动端多槽位跟踪支持 1..6 个独立配肥箱，同时允许手动输入剩余分钟以便中途补录。
 */
object CompostTimerSpec {
    const val MIN_SLOT_INDEX = 1
    const val MAX_SLOT_INDEX = 6
    const val MIN_CUSTOM_MINUTES = 1
    const val MAX_CUSTOM_MINUTES = 24 * 60 * 3
    const val MINUTES_PER_BAG = 16
    const val MIN_FORMULA_BAGS = 10
    const val MAX_LABEL_LENGTH = 24

    /** 上游事件到达允许的本地时钟窗（过去 30s 到未来 2s），防止陈旧/异常时钟事件污染倒计时。 */
    const val EVENT_CLOCK_PAST_WINDOW_MS = 30_000L
    const val EVENT_CLOCK_FUTURE_WINDOW_MS = 2_000L

    val OFFICIAL_BAG_TIERS: List<Int> = listOf(2, 10, 15, 20, 25, 30, 35, 40, 45, 50, 55, 60, 65, 70, 75)

    private val OFFICIAL_BAG_SET: Set<Int> = OFFICIAL_BAG_TIERS.toSet()
    private val HEX_ID_REGEX = Regex("^[0-9a-fA-F]{32}$")

    fun isOfficialBagTier(bags: Int): Boolean = bags in OFFICIAL_BAG_SET

    fun expectedDurationMinutes(bags: Int): Int {
        require(bags > 0) { "bags must be positive: $bags" }
        return maxOf(MIN_FORMULA_BAGS, bags) * MINUTES_PER_BAG
    }

    fun isValidOfficialBatch(bags: Int, minutes: Int): Boolean =
        isOfficialBagTier(bags) && minutes == expectedDurationMinutes(bags)

    fun isValidSlotIndex(slotIndex: Int): Boolean =
        slotIndex in MIN_SLOT_INDEX..MAX_SLOT_INDEX

    fun isValidTimerId(id: String): Boolean = HEX_ID_REGEX.matches(id)

    fun newTimerId(): String = UUID.randomUUID().toString().replace("-", "").lowercase()

    fun sanitizeLabel(raw: String): String =
        raw.replace(Regex("[\\r\\n\\t]+"), " ").trim().take(MAX_LABEL_LENGTH)
}

enum class CompostSlotStatus {
    RUNNING,
    READY,
    CLEARED,
}

/**
 * 单个配肥箱槽位持久化记录。
 *
 * 保留 `cleared` 墓碑标志以对齐上游 #1545：即便延迟重复事件再次到达，也绝不会撤销用户已手动取消/清空的槽位。
 */
@Serializable
data class CompostSlotRecord(
    val id: String,
    val slotIndex: Int = 1,
    val label: String = "",
    val bags: Int,
    val durationMinutes: Int,
    val startedAtMs: Long,
    val dueAtMs: Long,
    val reminderEnabled: Boolean = true,
    val notified: Boolean = false,
    val cleared: Boolean = false,
) {
    fun isStructurallyValid(): Boolean {
        if (!CompostTimerSpec.isValidTimerId(id)) return false
        if (!CompostTimerSpec.isValidSlotIndex(slotIndex)) return false
        if (bags <= 0 || bags > 999) return false
        if (durationMinutes !in CompostTimerSpec.MIN_CUSTOM_MINUTES..CompostTimerSpec.MAX_CUSTOM_MINUTES) return false
        if (startedAtMs <= 0L) return false
        val expectedDue = startedAtMs + durationMinutes.toLong() * 60_000L
        return dueAtMs == expectedDue && dueAtMs > startedAtMs
    }

    fun statusAt(nowMs: Long): CompostSlotStatus = when {
        cleared -> CompostSlotStatus.CLEARED
        notified || nowMs >= dueAtMs -> CompostSlotStatus.READY
        else -> CompostSlotStatus.RUNNING
    }

    fun remainingSeconds(nowMs: Long): Long {
        if (cleared || notified || nowMs >= dueAtMs) return 0L
        val diffMs = (dueAtMs - nowMs).coerceAtLeast(0L)
        return (diffMs + 999L) / 1000L
    }

    fun progressFraction(nowMs: Long): Float {
        if (cleared) return 0f
        if (notified || nowMs >= dueAtMs) return 1f
        val totalMs = (dueAtMs - startedAtMs).coerceAtLeast(1L)
        val elapsedMs = (nowMs - startedAtMs).coerceIn(0L, totalMs)
        return (elapsedMs.toDouble() / totalMs.toDouble()).toFloat().coerceIn(0f, 1f)
    }

    fun progressPercent(nowMs: Long): Int =
        (progressFraction(nowMs) * 100f).toInt().coerceIn(0, 100)
}

/** 外部自动检测（如常驻辅助）上报的官方配肥开工事件。 */
data class CompostBatchStartEvent(
    val id: String,
    val bags: Int,
    val minutes: Int,
    val startedAtMs: Long,
    val slotIndex: Int = 1,
)

@Serializable
data class CompostTimersFile(
    val schemaVersion: Int = COMPOST_TIMER_SCHEMA_VERSION,
    val updatedAtMs: Long = 0L,
    val reminderMuted: Boolean = false,
    val slots: List<CompostSlotRecord> = emptyList(),
)

data class CompostTimerSnapshot(
    val updatedAtMs: Long = 0L,
    val reminderMuted: Boolean = false,
    val activeSlots: List<CompostSlotRecord> = emptyList(),
) {
    fun runningCount(nowMs: Long): Int =
        activeSlots.count { it.statusAt(nowMs) == CompostSlotStatus.RUNNING }

    fun readyCount(nowMs: Long): Int =
        activeSlots.count { it.statusAt(nowMs) == CompostSlotStatus.READY }

    fun nextDueAtMs(nowMs: Long): Long? =
        activeSlots
            .asSequence()
            .filter { it.statusAt(nowMs) == CompostSlotStatus.RUNNING }
            .minOfOrNull { it.dueAtMs }

    fun slotByIndex(slotIndex: Int): CompostSlotRecord? =
        activeSlots.firstOrNull { it.slotIndex == slotIndex }

    companion object {
        val EMPTY = CompostTimerSnapshot()
    }
}
