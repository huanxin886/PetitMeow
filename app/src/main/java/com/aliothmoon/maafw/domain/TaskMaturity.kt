package com.aliothmoon.maafw.domain

/**
 * 任务成熟度分级（D9 契约）：
 * - [STABLE]：成熟稳定任务（缺省值，界面不额外展示徽章）
 * - [NEW]：新上线能力（卡片展示「新功能」徽章）
 * - [EXPERIMENTAL]：实验性任务（卡片展示「实验」警示徽章，首次启用受实验性护栏确认）
 */
enum class TaskMaturity(val wireValue: String) {
    STABLE("stable"),
    NEW("new"),
    EXPERIMENTAL("experimental");

    companion object {
        /** 容错解析 `interface.json` 或协议中的 `maturity` 字段；缺省、空白或未知值一律回落 [STABLE]。 */
        fun fromRaw(raw: String?): TaskMaturity {
            val normalized = raw?.trim()?.lowercase()
            if (normalized.isNullOrEmpty()) return STABLE
            return entries.firstOrNull { it.wireValue == normalized } ?: STABLE
        }
    }
}

/** 任务工作区与添加任务列表共用的成熟度筛选器。 */
enum class TaskMaturityFilter {
    ALL,
    STABLE,
    NEW,
    EXPERIMENTAL;

    fun matches(maturity: TaskMaturity): Boolean = when (this) {
        ALL -> true
        STABLE -> maturity == TaskMaturity.STABLE
        NEW -> maturity == TaskMaturity.NEW
        EXPERIMENTAL -> maturity == TaskMaturity.EXPERIMENTAL
    }
}

/** 各成熟度档位计数快照，用于筛选栏展示并保持纯 Kotlin 可测。 */
data class TaskMaturityCounts(
    val total: Int = 0,
    val stable: Int = 0,
    val newCount: Int = 0,
    val experimental: Int = 0,
) {
    fun countFor(filter: TaskMaturityFilter): Int = when (filter) {
        TaskMaturityFilter.ALL -> total
        TaskMaturityFilter.STABLE -> stable
        TaskMaturityFilter.NEW -> newCount
        TaskMaturityFilter.EXPERIMENTAL -> experimental
    }
}

fun countTaskMaturities(maturities: Iterable<TaskMaturity>): TaskMaturityCounts {
    var total = 0
    var stable = 0
    var newCount = 0
    var experimental = 0
    for (maturity in maturities) {
        total++
        when (maturity) {
            TaskMaturity.STABLE -> stable++
            TaskMaturity.NEW -> newCount++
            TaskMaturity.EXPERIMENTAL -> experimental++
        }
    }
    return TaskMaturityCounts(
        total = total,
        stable = stable,
        newCount = newCount,
        experimental = experimental,
    )
}

fun filterConfiguredTasksByMaturity(
    tasks: List<ResolvedConfiguredTask>,
    filter: TaskMaturityFilter,
): List<ResolvedConfiguredTask> =
    if (filter == TaskMaturityFilter.ALL) tasks else tasks.filter { filter.matches(it.maturity) }

fun filterCatalogGroupsByMaturity(
    catalog: List<TaskCatalogGroup>,
    filter: TaskMaturityFilter,
): List<TaskCatalogGroup> {
    if (filter == TaskMaturityFilter.ALL) return catalog
    return catalog.mapNotNull { group ->
        val matched = group.tasks.filter { filter.matches(it.maturity) }
        if (matched.isEmpty()) null else group.copy(tasks = matched)
    }
}

/**
 * 判断一次勾选/启用操作是否需要弹出实验性任务风险确认。
 *
 * 兼容不变量：
 * 1. 取消勾选（`enabling == false`）永不拦截，确保老用户随时可关闭已有配置中的实验性任务；
 * 2. 全局开关 [experimentalTasksEnabled] 开启后不再弹窗；
 * 3. 本次会话内已确认过该任务（[acknowledgedInSession]）不再重复打扰。
 */
fun requiresExperimentalGuardrail(
    maturity: TaskMaturity,
    enabling: Boolean,
    experimentalTasksEnabled: Boolean,
    acknowledgedInSession: Boolean,
): Boolean = maturity == TaskMaturity.EXPERIMENTAL &&
    enabling &&
    !experimentalTasksEnabled &&
    !acknowledgedInSession
