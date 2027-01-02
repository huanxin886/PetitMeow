package io.github.huanxin886.petitmeow.core.notification

import kotlinx.serialization.SerialName
import kotlinx.serialization.Serializable
import java.util.Locale

/** 统一通知事件严重度：跨全渠道驱动颜色、优先级与免打扰穿透策略。 */
@Serializable
enum class NotificationSeverity {
    SUCCESS,
    INFO,
    WARNING,
    ERROR,
}

/** 统一通知事件类型：覆盖运行生命周期、周期进度、任务告警、异常、稀有事件、定时与测试。 */
@Serializable
enum class NotificationEventType(
    val wireName: String,
    val defaultSeverity: NotificationSeverity,
    val badgeEmoji: String,
) {
    RUN_STARTED("run_started", NotificationSeverity.INFO, "\uD83D\uDE80"),
    RUN_COMPLETED("run_completed", NotificationSeverity.SUCCESS, "\u2705"),
    RUN_PARTIAL("run_partial", NotificationSeverity.WARNING, "\u26A0\uFE0F"),
    RUN_FAILED("run_failed", NotificationSeverity.ERROR, "\u274C"),
    SERVICE_DIED("service_died", NotificationSeverity.ERROR, "\u274C"),
    MANUAL_STOP("manual_stop", NotificationSeverity.INFO, "\u23F9\uFE0F"),
    TIME_LIMIT("time_limit", NotificationSeverity.WARNING, "\u23F0"),
    PROGRESS_TICK("progress_tick", NotificationSeverity.INFO, "\uD83D\uDCCA"),
    TASK_ALERT("task_alert", NotificationSeverity.WARNING, "\u26A0\uFE0F"),
    RUNTIME_ANOMALY("runtime_anomaly", NotificationSeverity.ERROR, "\uD83D\uDEA8"),
    RARE_EVENT("rare_event", NotificationSeverity.SUCCESS, "\u2728"),
    SCHEDULE_EVENT("schedule_event", NotificationSeverity.INFO, "\u2B50"),
    TEST("test", NotificationSeverity.INFO, "\uD83D\uDD14"),
}

/** 业务域标准标识常量（字符串开放模型，新业务域可无侵入扩展）。 */
object TaskDomains {
    const val FISHING: String = "fishing"
    const val WOODCUTTING: String = "woodcutting"
    const val FLOWER: String = "flower"
    const val CRAFT_SHOP: String = "craft_shop"
    const val ROUTINE: String = "routine"
    const val EXPLORE: String = "explore"
    const val MAPPING: String = "mapping"
    const val LIFECYCLE: String = "lifecycle"
    const val STAR_ORDER: String = "star_order"
    const val SCHEDULE: String = "schedule"
    const val GENERAL: String = "general"

    /** 供 UI 域筛选与批量开关按稳定顺序展示的 8 大任务域（覆盖全部 48 个任务）。 */
    val TASK_DOMAIN_ORDER: List<String> = listOf(
        FISHING,
        WOODCUTTING,
        FLOWER,
        CRAFT_SHOP,
        ROUTINE,
        EXPLORE,
        MAPPING,
        LIFECYCLE,
    )
}

/**
 * 权威 49 任务 -> 业务域映射与兼容解析器。
 *
 * 优先按规范 `taskId` 精确查表，其次按 PI group 归一化，最后回退旧名称启发式匹配，
 * 避免业务代码散落脆弱的中文或子串判断。
 */
object TaskDomainResolver {
    private val KNOWN_TASK_DOMAINS: Map<String, String> = mapOf(
        // 钓鱼 (6)
        "PetitFixedFishing" to TaskDomains.FISHING,
        "PetitCoastalFishing" to TaskDomains.FISHING,
        "PetitRiverFishing" to TaskDomains.FISHING,
        "PetitInlandLakeFishing" to TaskDomains.FISHING,
        "PetitBazaarBridgeFishing" to TaskDomains.FISHING,
        "PetitAutoReel" to TaskDomains.FISHING,
        // 伐木 (1)
        "PetitAutoWoodcutting" to TaskDomains.WOODCUTTING,
        // 采花 (1)
        "PetitAutoFlowerPicking" to TaskDomains.FLOWER,
        // 烹饪/制作/商店 (5)
        "PetitAutoCooking" to TaskDomains.CRAFT_SHOP,
        "PetitAssistCrafting" to TaskDomains.CRAFT_SHOP,
        "PetitShopBulkBuy" to TaskDomains.CRAFT_SHOP,
        "PetitGlenSellDailyFish" to TaskDomains.CRAFT_SHOP,
        "PetitStaminaResupply" to TaskDomains.CRAFT_SHOP,
        // 日常领取与扩展日常实验子项 (19)
        "PetitClaimMail" to TaskDomains.ROUTINE,
        "PetitClaimEvents" to TaskDomains.ROUTINE,
        "PetitClaimFootprints" to TaskDomains.ROUTINE,
        "PetitClaimEncyclopedia" to TaskDomains.ROUTINE,
        "PetitAlbumSync" to TaskDomains.ROUTINE,
        "PetitClaimBazaarDaily" to TaskDomains.ROUTINE,
        "PetitVisitStarCode" to TaskDomains.ROUTINE,
        "PetitRedeemCodes" to TaskDomains.ROUTINE,
        "PetitOpenMeteors" to TaskDomains.ROUTINE,
        "PetitDailyFriendChat" to TaskDomains.ROUTINE,
        "PetitDailyNeighbor" to TaskDomains.ROUTINE,
        "PetitNpcChat" to TaskDomains.ROUTINE,
        "PetitExtStarAnchor" to TaskDomains.ROUTINE,
        "PetitExtYunguoCommission" to TaskDomains.ROUTINE,
        "PetitExtCropMarket" to TaskDomains.ROUTINE,
        "PetitExtPhoto78" to TaskDomains.ROUTINE,
        "PetitExtRebelStone" to TaskDomains.ROUTINE,
        "PetitExtNpcGift" to TaskDomains.ROUTINE,
        "PetitExtLucaTree" to TaskDomains.ROUTINE,
        // 探索/拾取/辅助 (11)
        "PetitCoastalPickup" to TaskDomains.EXPLORE,
        "PetitExplorationAssist" to TaskDomains.EXPLORE,
        "PetitAutoPickup" to TaskDomains.EXPLORE,
        "PetitAutoBugCatch" to TaskDomains.EXPLORE,
        "PetitAutoTongs" to TaskDomains.EXPLORE,
        "PetitAutoRhythm" to TaskDomains.EXPLORE,
        "PetitRhythmChallenge" to TaskDomains.EXPLORE,
        "PetitAutoEat" to TaskDomains.EXPLORE,
        "PetitAutoDialogue" to TaskDomains.EXPLORE,
        "PetitAutoNavigate" to TaskDomains.EXPLORE,
        "PetitCustomSequence" to TaskDomains.EXPLORE,
        // 地图与蓝图 (3)
        "PetitPlanetBlueprintBuild" to TaskDomains.MAPPING,
        "PetitIslandMapInit" to TaskDomains.MAPPING,
        "PetitIslandMapUpdate" to TaskDomains.MAPPING,
        // 生命周期与调试 (4)
        "PetitStartApp" to TaskDomains.LIFECYCLE,
        "PetitStopApp" to TaskDomains.LIFECYCLE,
        "PetitAutoRecovery" to TaskDomains.LIFECYCLE,
        "PetitInspectUI" to TaskDomains.LIFECYCLE,
    )

    private val KNOWN_TASK_DOMAINS_LOWER: Map<String, String> =
        KNOWN_TASK_DOMAINS.entries.associate { (k, v) -> k.lowercase(Locale.ROOT) to v }

    /** 权威 48 个内置任务 ID 列表（与 `config/interface_src/tasks` 声明一一对应）。 */
    val ALL_KNOWN_TASK_IDS: List<String> = KNOWN_TASK_DOMAINS.keys.toList()

    /** 按域分组的 48 任务权威映射（保序）。 */
    val TASKS_BY_DOMAIN: Map<String, List<String>> = TaskDomains.TASK_DOMAIN_ORDER.associateWith { domain ->
        KNOWN_TASK_DOMAINS.entries.filter { it.value == domain }.map { it.key }
    }

    fun resolveDomain(
        taskId: String?,
        groupHint: String? = null,
    ): String {
        val trimmed = taskId?.trim().orEmpty()
        if (trimmed.isNotEmpty()) {
            KNOWN_TASK_DOMAINS[trimmed]?.let { return it }
            val lower = trimmed.lowercase(Locale.ROOT)
            KNOWN_TASK_DOMAINS_LOWER[lower]?.let { return it }
            when {
                "woodcut" in lower -> return TaskDomains.WOODCUTTING
                "fish" in lower || "reel" in lower || "bazaar" in lower && "daily" !in lower -> return TaskDomains.FISHING
                "flower" in lower -> return TaskDomains.FLOWER
                "cook" in lower || "craft" in lower || "shop" in lower || "stamina" in lower || "sell" in lower ->
                    return TaskDomains.CRAFT_SHOP
                "blueprint" in lower || "islandmap" in lower || "map" in lower -> return TaskDomains.MAPPING
                "claim" in lower || "album" in lower || "daily" in lower || "redeem" in lower ||
                    "meteor" in lower || "starcode" in lower || "npcchat" in lower -> return TaskDomains.ROUTINE
                "startapp" in lower || "stopapp" in lower || "recovery" in lower || "inspect" in lower ->
                    return TaskDomains.LIFECYCLE
                "pickup" in lower || "explore" in lower || "bug" in lower || "tongs" in lower ||
                    "rhythm" in lower || "eat" in lower || "dialogue" in lower || "navigate" in lower ->
                    return TaskDomains.EXPLORE
                "star_order" in lower || "starorder" in lower -> return TaskDomains.STAR_ORDER
            }
        }
        return when (groupHint?.trim()?.lowercase(Locale.ROOT)) {
            "game_control", "developer" -> TaskDomains.LIFECYCLE
            "routine" -> TaskDomains.ROUTINE
            "periodic" -> TaskDomains.FISHING
            "gathering" -> TaskDomains.EXPLORE
            "crafting" -> TaskDomains.CRAFT_SHOP
            "mapping" -> TaskDomains.MAPPING
            "assist" -> TaskDomains.EXPLORE
            else -> TaskDomains.GENERAL
        }
    }

    fun taskRefOf(
        taskId: String,
        taskInstanceId: String = "",
        displayName: String = taskId,
        explicitDomain: String? = null,
        groupHint: String? = null,
    ): TaskRef {
        val domain = explicitDomain?.trim()?.takeIf(String::isNotEmpty)
            ?: resolveDomain(taskId = taskId, groupHint = groupHint)
        return TaskRef(
            taskId = taskId,
            taskInstanceId = taskInstanceId,
            displayName = displayName.ifBlank { taskId },
            domain = domain,
        )
    }

    fun isWoodcutting(taskRef: TaskRef?): Boolean {
        if (taskRef == null) return false
        if (taskRef.domain.equals(TaskDomains.WOODCUTTING, ignoreCase = true)) return true
        return taskRef.taskId.equals("PetitAutoWoodcutting", ignoreCase = true)
    }

    fun isBazaarBridgeFishing(taskRef: TaskRef?): Boolean {
        if (taskRef == null) return false
        if (taskRef.taskId.equals("PetitBazaarBridgeFishing", ignoreCase = true)) return true
        val lowerId = taskRef.taskId.lowercase(Locale.ROOT)
        return taskRef.domain.equals(TaskDomains.FISHING, ignoreCase = true) && "bazaar" in lowerId
    }
}

/** 统一任务引用：同时承载规范 taskId、多实例 ID、展示名与所属业务域。 */
@Serializable
data class TaskRef(
    val taskId: String,
    val taskInstanceId: String = "",
    val displayName: String = taskId,
    val domain: String = TaskDomains.GENERAL,
)

/** 事件时间窗口。 */
@Serializable
data class EventTiming(
    val startedAtMs: Long,
    val endedAtMs: Long,
    val durationSecs: Long = ((endedAtMs - startedAtMs) / 1000L).coerceAtLeast(0L),
    val crossesCalendarDay: Boolean = false,
)

/** 任务队列单项结果。 */
@Serializable
data class EventTaskItem(
    val taskId: String = "",
    val name: String,
    val domain: String = TaskDomains.GENERAL,
    val success: Boolean,
    val detail: String? = null,
)

/** 队列执行汇总。 */
@Serializable
data class EventQueueSummary(
    val total: Int,
    val succeeded: Int,
    val failed: Int,
    val cancelled: Int = 0,
    val currentTaskName: String? = null,
    val items: List<EventTaskItem> = emptyList(),
)

/** Phase U2 操作耗时瓶颈摘要项（通常取 Top-2 注入完成/进度通知报告）。 */
@Serializable
data class TimingBottleneckItem(
    val category: String,
    val tag: String,
    val count: Long = 0L,
    val exclMs: Double = 0.0,
    val avgMs: Double = 0.0,
    val p95Ms: Double = 0.0,
) {
    /** 渲染紧凑单条耗时瓶颈描述（如 `capture/frame_grab (p95=42ms, excl=380ms, n=12)`）。 */
    fun formatCompact(): String {
        val label = if (tag.isNotBlank() && tag != category) "$category/$tag" else category
        val parts = buildList {
            if (p95Ms.isFinite() && p95Ms > 0.0) add("p95=${formatMs(p95Ms)}")
            else if (avgMs.isFinite() && avgMs > 0.0) add("avg=${formatMs(avgMs)}")
            if (exclMs.isFinite() && exclMs > 0.0) add("excl=${formatMs(exclMs)}")
            if (count > 0L) add("n=$count")
        }
        return if (parts.isEmpty()) label else "$label (${parts.joinToString(", ")})"
    }

    companion object {
        fun formatSummary(items: List<TimingBottleneckItem>, limit: Int = 2): String =
            items.take(limit.coerceAtLeast(0))
                .map(TimingBottleneckItem::formatCompact)
                .filter(String::isNotBlank)
                .joinToString("; ")

        private fun formatMs(ms: Double): String {
            if (!ms.isFinite() || ms < 0.0) return "0ms"
            return if (ms >= 1000.0) {
                String.format(Locale.US, "%.2fs", ms / 1000.0)
            } else if (ms >= 10.0) {
                String.format(Locale.US, "%.0fms", ms)
            } else {
                String.format(Locale.US, "%.1fms", ms)
            }
        }
    }
}

/**
 * 泛型业务域数据区块，支持钓鱼/伐木/星订单/采花/烹饪/日常/拾取等任务无侵入扩展通知内容。
 */
@Serializable
sealed interface DomainSection {
    val id: String
    val title: String
    val icon: String

    @Serializable
    @SerialName("key_values")
    data class KeyValues(
        override val id: String,
        override val title: String,
        val entries: List<Entry>,
        override val icon: String = "",
    ) : DomainSection {
        @Serializable
        data class Entry(
            val key: String,
            val value: String,
        )
    }

    @Serializable
    @SerialName("list_block")
    data class ListBlock(
        override val id: String,
        override val title: String,
        val items: List<String>,
        override val icon: String = "",
    ) : DomainSection

    @Serializable
    @SerialName("notice")
    data class Notice(
        override val id: String,
        override val title: String,
        val text: String,
        val severity: NotificationSeverity = NotificationSeverity.INFO,
        override val icon: String = "",
    ) : DomainSection
}

/** 统一任务通知事件模型（纯 Kotlin 不可变数据模型）。 */
@Serializable
data class TaskNotificationEvent(
    val eventId: String,
    val executionId: String = "",
    val type: NotificationEventType,
    val severity: NotificationSeverity = type.defaultSeverity,
    val taskRef: TaskRef? = null,
    val involvedTasks: List<TaskRef> = emptyList(),
    val profileName: String? = null,
    val title: String = "",
    val summary: String = "",
    val statusLabel: String = "",
    val timing: EventTiming? = null,
    val queue: EventQueueSummary? = null,
    val errorCode: String? = null,
    val stopReason: String? = null,
    val timingBottlenecks: List<TimingBottleneckItem> = emptyList(),
    /** 当上游已预渲染耗时瓶颈摘要但未附原始列表时，作为 `{timing_summary}` 回退文本。 */
    val timingSummaryOverride: String? = null,
    /** 当前手机电量摘要（例如 `82% (充电中)`），不可观测时为 null，供 `{battery}` 占位符使用。 */
    val batterySummary: String? = null,
    val sections: List<DomainSection> = emptyList(),
    val logTail: List<String> = emptyList(),
    val timestampMs: Long = 0L,
    /** 可选显式去重键（受有界 TTL 缓存保护）。 */
    val dedupKey: String? = null,
    /** 可选高频事件合并分组键（如 `radiant_catch:<execId>:<taskId>`）。 */
    val coalesceGroupKey: String? = null,
    /** 显式免打扰穿透标记（如致命风控/人工测试）。 */
    val bypassQuietHours: Boolean = false,
    val compact: Boolean = false,
) {
    /** 归并主任务与涉及任务列表，供任务级过滤规则统一判定。 */
    fun allCandidateTasks(): List<TaskRef> {
        if (taskRef == null) return involvedTasks
        if (involvedTasks.isEmpty()) return listOf(taskRef)
        val out = ArrayList<TaskRef>(involvedTasks.size + 1)
        out.add(taskRef)
        for (item in involvedTasks) {
            if (item.taskId != taskRef.taskId || item.taskInstanceId != taskRef.taskInstanceId) {
                out.add(item)
            }
        }
        return out
    }
}
