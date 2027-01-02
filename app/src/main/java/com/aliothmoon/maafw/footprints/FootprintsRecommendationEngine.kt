package com.aliothmoon.maafw.footprints

import com.aliothmoon.maafw.ui.handbook.HandbookMultiSelection
import com.aliothmoon.maafw.util.PinyinSearch

/** 单条常驻足迹在结合扫描/记录簿后推导出的展示状态（严格对齐上游 `records/footprints/index.ts`）。 */
enum class FootprintRowStatus(val wire: String) {
    PROGRESS("progress"),
    READY("ready"),
    STAMPED("stamped"),
    HIDDEN("hidden"),
    GATED("gated"),
    REVIEW("review"),
    OLD("old"),
    UNKNOWN("unknown"),
}

/** 足迹奖励汇总（足迹点数与露卡数）。 */
data class FootprintRewardSummary(
    val footprints: Long = 0L,
    val luca: Long = 0L,
) {
    operator fun plus(other: FootprintRewardSummary): FootprintRewardSummary = FootprintRewardSummary(
        footprints = footprints + other.footprints,
        luca = luca + other.luca,
    )

    companion object {
        val ZERO: FootprintRewardSummary = FootprintRewardSummary()
    }
}

/** 卡片底部奖励标签类型：下档 / 可领 / 首档（已盖章或旧读数不展示下档）。 */
enum class FootprintCardRewardKind {
    NEXT_STAGE,
    READY,
    FIRST_STAGE,
}

/** 卡片底部待展示的目标档位奖励。 */
data class FootprintCardReward(
    val kind: FootprintCardRewardKind,
    val tier: FootprintTier,
)

/** 合并目录与账号记录后的单条足迹视图模型。 */
data class FootprintRow(
    val item: FootprintAchievement,
    val card: FootprintCardRecord?,
    val status: FootprintRowStatus,
    val nextTier: FootprintTier?,
    val gap: Long?,
    val ratio: Double?,
) {
    /** 当前卡片应当展示的奖励（进行中/可领为本档，未解锁/未读到预览首档，已盖章/旧读数返回 null）。 */
    val cardReward: FootprintCardReward?
        get() = when (status) {
            FootprintRowStatus.PROGRESS -> nextTier?.let { FootprintCardReward(FootprintCardRewardKind.NEXT_STAGE, it) }
            FootprintRowStatus.READY -> nextTier?.let { FootprintCardReward(FootprintCardRewardKind.READY, it) }
            FootprintRowStatus.HIDDEN,
            FootprintRowStatus.GATED,
            FootprintRowStatus.UNKNOWN,
            -> item.tiers.firstOrNull()?.let { FootprintCardReward(FootprintCardRewardKind.FIRST_STAGE, it) }
            FootprintRowStatus.STAMPED,
            FootprintRowStatus.REVIEW,
            FootprintRowStatus.OLD,
            -> null
        }

    /** 该条目全部档位奖励合计。 */
    val totalReward: FootprintRewardSummary
        get() = FootprintRewardSummary(
            footprints = item.totalFootprints,
            luca = item.totalLuca,
        )
}

/** 按 16 个分组归类的足迹手册视图。 */
data class FootprintGroupJournal(
    val groupNo: Int,
    val name: String,
    val road: String,
    val visibleDone: Int?,
    val visibleTotal: Int?,
    val rows: List<FootprintRow>,
) {
    val catalogStages: Int get() = rows.sumOf { it.item.stageCount }
}

/** 全量常驻足迹手册快照（由目录 + 账号进度簿一次性派生）。 */
data class FootprintJournal(
    val rows: List<FootprintRow>,
    val groups: List<FootprintGroupJournal>,
    val visibleDoneStages: Int?,
    val visibleTotalStages: Int?,
    val stampedKeys: Set<String>,
    val statusCounts: Map<FootprintRowStatus, Int>,
) {
    fun count(status: FootprintRowStatus): Int = statusCounts[status] ?: 0
}

/** 全图鉴浏览模式下的目录排序方式（默认 / 总足迹 / 总露卡）。 */
enum class FootprintCatalogOrder {
    DEFAULT,
    POINTS,
    LUCA,
}

/** 常驻足迹多维检索与推荐筛选状态。 */
data class FootprintBrowseFilter(
    val query: String = "",
    val roads: HandbookMultiSelection<String> = HandbookMultiSelection.empty(),
    val groups: HandbookMultiSelection<Int> = HandbookMultiSelection.empty(),
    val statuses: HandbookMultiSelection<FootprintRowStatus> = HandbookMultiSelection.empty(),
    val visibilities: HandbookMultiSelection<FootprintVisibility> = HandbookMultiSelection.empty(),
    val stepCounts: HandbookMultiSelection<Int> = HandbookMultiSelection.empty(),
    val revealHidden: Boolean = false,
    val recommendationOrder: FootprintSortOrder = FootprintSortOrder.RATIO,
    val catalogOrder: FootprintCatalogOrder = FootprintCatalogOrder.DEFAULT,
) {
    /** 仅正选「进行中」状态且无其他状态排除时自动进入下一档推荐排序视图。 */
    val isRecommendationMode: Boolean
        get() = statuses.included.size == 1 &&
            FootprintRowStatus.PROGRESS in statuses.included &&
            statuses.excluded.isEmpty()

    val hasActiveFilters: Boolean
        get() = query.isNotBlank() ||
            !roads.isEmpty ||
            !groups.isEmpty ||
            !statuses.isEmpty ||
            !visibilities.isEmpty ||
            !stepCounts.isEmpty ||
            catalogOrder != FootprintCatalogOrder.DEFAULT

    companion object {
        val DEFAULT: FootprintBrowseFilter = FootprintBrowseFilter()
    }
}

/** 下一档推荐排序结果（仅含当前确认处于 `PROGRESS` 且存在明确档位/缺口的条目）。 */
data class FootprintSuggestionsResult(
    val items: List<FootprintRow>,
    val nextStageRewards: FootprintRewardSummary,
)

/** 足迹图鉴筛选与推荐综合输出。 */
data class FootprintBrowseResult(
    val items: List<FootprintRow>,
    val isRecommendationMode: Boolean,
    val nextStageRewards: FootprintRewardSummary?,
    val totalCatalogRewards: FootprintRewardSummary,
    val foldedHiddenCount: Int,
    val canRevealHidden: Boolean,
    val statusCounts: Map<FootprintRowStatus, Int>,
    val roadCounts: Map<String, Int>,
    val groupCounts: Map<Int, Int>,
    val availableStatuses: List<FootprintRowStatus>,
)

/**
 * 常驻足迹推荐与图鉴筛选引擎（纯 Kotlin，严格对齐上游 PR #1947）：
 * - 「缺失读数绝不当作零」：仅当前确认且档位明确的 `PROGRESS` 条目参与 `ratio | gap | luca` 下一档推荐，
 *   旧读数（`OLD`）与待核对（`REVIEW`）绝不混入推荐；
 * - 隐藏成就默认折叠（除非用户输入搜索词、显式筛选隐藏/未解锁或主动点击展开），
 *   但路线/分组/状态交叉计数始终按折叠前的完整匹配池统计；
 * - 路线（`road`）与分组（`group`）支持联动裁剪。
 */
object FootprintsRecommendationEngine {

    /** 从目录与账号进度簿构建完整手册快照。 */
    fun buildJournal(
        catalog: FootprintsCatalog,
        book: AccountFootprintsBook?,
    ): FootprintJournal {
        val scan = book?.scan
        val seen = scan?.seen.orEmpty()
        val unclear = scan?.unclear.orEmpty()
        val rows = catalog.achievements.map { item ->
            val card = book?.cards?.get(item.key)
            val status = when {
                scan == null -> FootprintRowStatus.UNKNOWN
                item.key in seen && card?.state == FootprintCardState.READY -> FootprintRowStatus.READY
                item.key in unclear -> FootprintRowStatus.REVIEW
                item.key in seen && card != null -> when (card.state) {
                    FootprintCardState.PROGRESS -> FootprintRowStatus.PROGRESS
                    FootprintCardState.READY -> FootprintRowStatus.READY
                    FootprintCardState.STAMPED -> FootprintRowStatus.STAMPED
                }
                card != null -> FootprintRowStatus.OLD
                !scan.whole -> FootprintRowStatus.UNKNOWN
                item.isSecret -> FootprintRowStatus.HIDDEN
                item.isGated -> FootprintRowStatus.GATED
                else -> FootprintRowStatus.REVIEW
            }
            val nextTier = card?.stage?.let { item.tier(it) }
            val activeCurrent = if (status == FootprintRowStatus.PROGRESS) card?.current else null
            val gap = if (nextTier != null && activeCurrent != null) {
                (nextTier.target - activeCurrent).coerceAtLeast(0L)
            } else {
                null
            }
            val ratio = if (nextTier != null && activeCurrent != null && nextTier.target > 0L) {
                activeCurrent.toDouble() / nextTier.target.toDouble()
            } else {
                null
            }
            FootprintRow(
                item = item,
                card = card,
                status = status,
                nextTier = nextTier,
                gap = gap,
                ratio = ratio,
            )
        }

        val rowsByGroup = rows.groupBy { it.item.groupNo }
        val groups = catalog.groups.map { grp ->
            val reported = scan?.groups?.get(grp.groupNo)
            FootprintGroupJournal(
                groupNo = grp.groupNo,
                name = grp.group,
                road = grp.road,
                visibleDone = reported?.done,
                visibleTotal = reported?.total,
                rows = rowsByGroup[grp.groupNo].orEmpty(),
            )
        }

        val (visibleDone, visibleTotal) = if (scan?.whole == true && scan.groups.isNotEmpty()) {
            var d = 0
            var t = 0
            for (cnt in scan.groups.values) {
                d += cnt.done
                t += cnt.total
            }
            d to t
        } else {
            null to null
        }

        val stampedKeys = rows
            .asSequence()
            .filter { it.status == FootprintRowStatus.STAMPED }
            .map { it.item.key }
            .toCollection(LinkedHashSet())

        val statusCounts = LinkedHashMap<FootprintRowStatus, Int>()
        for (row in rows) {
            statusCounts[row.status] = (statusCounts[row.status] ?: 0) + 1
        }

        return FootprintJournal(
            rows = rows,
            groups = groups,
            visibleDoneStages = visibleDone,
            visibleTotalStages = visibleTotal,
            stampedKeys = stampedKeys,
            statusCounts = statusCounts,
        )
    }

    /**
     * 对进行中的有效条目按 `ratio | gap | luca` 排序并汇总「各达下一档」总足迹与总露卡奖励。
     */
    fun recommend(
        rows: List<FootprintRow>,
        order: FootprintSortOrder,
    ): FootprintSuggestionsResult {
        val eligible = rows.filter { row ->
            row.status == FootprintRowStatus.PROGRESS &&
                row.nextTier != null &&
                row.gap != null &&
                row.ratio != null
        }
        val comparator: Comparator<FootprintRow> = when (order) {
            FootprintSortOrder.RATIO -> compareByDescending<FootprintRow> { it.ratio!! }
                .thenBy { it.gap!! }
                .thenByDescending { it.nextTier!!.luca }
                .thenBy { it.item.key }
            FootprintSortOrder.GAP -> compareBy<FootprintRow> { it.gap!! }
                .thenByDescending { it.ratio!! }
                .thenByDescending { it.nextTier!!.luca }
                .thenBy { it.item.key }
            FootprintSortOrder.LUCA -> compareByDescending<FootprintRow> { it.nextTier!!.luca }
                .thenByDescending { it.nextTier!!.footprints }
                .thenByDescending { it.ratio!! }
                .thenBy { it.gap!! }
                .thenBy { it.item.key }
        }
        val sorted = eligible.sortedWith(comparator)
        var totalPoints = 0L
        var totalLuca = 0L
        for (row in sorted) {
            val reward = row.nextTier!!
            totalPoints += reward.footprints
            totalLuca += reward.luca
        }
        return FootprintSuggestionsResult(
            items = sorted,
            nextStageRewards = FootprintRewardSummary(footprints = totalPoints, luca = totalLuca),
        )
    }

    /** 当路线多选变化时，自动裁剪不再属于已选路线的分组子筛选（保留空选与合法反选）。 */
    fun pruneGroupsForRoads(
        catalog: FootprintsCatalog,
        filter: FootprintBrowseFilter,
    ): FootprintBrowseFilter {
        if (filter.roads.isEmpty || filter.groups.isEmpty) return filter
        val allowedGroupNos = catalog.groups
            .filter { filter.roads.matches(it.road) }
            .mapTo(HashSet()) { it.groupNo }
        val nextIncluded = filter.groups.included.filterTo(LinkedHashSet()) { it in allowedGroupNos }
        val nextExcluded = filter.groups.excluded.filterTo(LinkedHashSet()) { it in allowedGroupNos }
        return filter.copy(
            groups = HandbookMultiSelection(included = nextIncluded, excluded = nextExcluded),
        )
    }

    /**
     * 执行完整图鉴浏览、多选/反选筛选、隐藏成就折叠与推荐排序：
     * - 保留搜索词、路线与分组选择不因切换「进行中」状态丢失；
     * - 隐藏项默认折叠，不干扰交叉计数。
     */
    fun browse(
        journal: FootprintJournal,
        filter: FootprintBrowseFilter,
        textMatcher: (query: String, row: FootprintRow) -> Boolean = ::defaultRowMatcher,
    ): FootprintBrowseResult {
        val trimmedQuery = filter.query.trim()
        val queryMatched = if (trimmedQuery.isEmpty()) {
            journal.rows
        } else {
            journal.rows.filter { row -> textMatcher(trimmedQuery, row) }
        }

        fun matchesNonStatus(row: FootprintRow): Boolean =
            filter.roads.matches(row.item.road) &&
                filter.groups.matches(row.item.groupNo) &&
                filter.visibilities.matches(row.item.visibility) &&
                filter.stepCounts.matches(row.item.stageCount)

        // 交叉计数：每个维度在满足其余所有维度条件下统计，便于 0 项也可被取消
        val statusCounts = LinkedHashMap<FootprintRowStatus, Int>()
        val roadCounts = LinkedHashMap<String, Int>()
        val groupCounts = LinkedHashMap<Int, Int>()
        for (row in queryMatched) {
            if (matchesNonStatus(row)) {
                statusCounts[row.status] = (statusCounts[row.status] ?: 0) + 1
            }
            val matchesStatusVisStep = filter.statuses.matches(row.status) &&
                filter.visibilities.matches(row.item.visibility) &&
                filter.stepCounts.matches(row.item.stageCount)
            if (matchesStatusVisStep) {
                if (filter.groups.matches(row.item.groupNo)) {
                    roadCounts[row.item.road] = (roadCounts[row.item.road] ?: 0) + 1
                }
                if (filter.roads.matches(row.item.road)) {
                    groupCounts[row.item.groupNo] = (groupCounts[row.item.groupNo] ?: 0) + 1
                }
            }
        }

        val fullMatched = queryMatched.filter { row ->
            matchesNonStatus(row) && filter.statuses.matches(row.status)
        }

        // 仅未记录的隐藏成就可折叠；搜索、显式选中隐藏可见性或隐藏状态时自动展开
        val explicitReveal = trimmedQuery.isNotEmpty() ||
            FootprintVisibility.SECRET in filter.visibilities.included ||
            FootprintRowStatus.HIDDEN in filter.statuses.included
        val foldable: (FootprintRow) -> Boolean = { row -> row.card == null && row.item.isSecret }
        val canRevealHidden = !explicitReveal && fullMatched.any(foldable)
        val visibleRows = if (canRevealHidden && !filter.revealHidden) {
            fullMatched.filterNot(foldable)
        } else {
            fullMatched
        }
        val foldedCount = fullMatched.size - visibleRows.size

        val totalCatalogRewards = visibleRows.fold(FootprintRewardSummary.ZERO) { acc, row ->
            acc + row.totalReward
        }

        val isRecMode = filter.isRecommendationMode
        val (orderedItems, nextRewards) = if (isRecMode) {
            val rec = recommend(visibleRows, filter.recommendationOrder)
            rec.items to rec.nextStageRewards
        } else {
            sortCatalogRows(visibleRows, filter.catalogOrder) to null
        }

        val availableStatuses = FootprintRowStatus.entries.filter { st ->
            (statusCounts[st] ?: 0) > 0 ||
                st in filter.statuses.included ||
                st in filter.statuses.excluded ||
                ((statusCounts[FootprintRowStatus.UNKNOWN] ?: 0) == 0 &&
                    (st == FootprintRowStatus.PROGRESS || st == FootprintRowStatus.STAMPED || st == FootprintRowStatus.HIDDEN))
        }

        return FootprintBrowseResult(
            items = orderedItems,
            isRecommendationMode = isRecMode,
            nextStageRewards = nextRewards,
            totalCatalogRewards = totalCatalogRewards,
            foldedHiddenCount = foldedCount,
            canRevealHidden = canRevealHidden,
            statusCounts = statusCounts,
            roadCounts = roadCounts,
            groupCounts = groupCounts,
            availableStatuses = availableStatuses,
        )
    }

    fun sortCatalogRows(
        rows: List<FootprintRow>,
        order: FootprintCatalogOrder,
    ): List<FootprintRow> = when (order) {
        FootprintCatalogOrder.DEFAULT -> rows
        FootprintCatalogOrder.POINTS -> rows.sortedWith(
            compareByDescending<FootprintRow> { it.item.totalFootprints }
                .thenByDescending { it.item.totalLuca }
                .thenBy { it.item.key },
        )
        FootprintCatalogOrder.LUCA -> rows.sortedWith(
            compareByDescending<FootprintRow> { it.item.totalLuca }
                .thenByDescending { it.item.totalFootprints }
                .thenBy { it.item.key },
        )
    }

    private fun defaultRowMatcher(query: String, row: FootprintRow): Boolean {
        val item = row.item
        return PinyinSearch.matchesAllTokens(
            query,
            item.title,
            item.metric,
            item.group,
            item.road,
            item.key,
        )
    }
}
