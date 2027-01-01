package com.aliothmoon.maafw.ui.stats

import android.content.Context
import android.content.Intent
import androidx.annotation.StringRes
import androidx.compose.foundation.BorderStroke
import androidx.compose.foundation.clickable
import androidx.compose.foundation.layout.Arrangement
import androidx.compose.foundation.layout.Box
import androidx.compose.foundation.layout.Column
import androidx.compose.foundation.layout.ExperimentalLayoutApi
import androidx.compose.foundation.layout.FlowRow
import androidx.compose.foundation.layout.Row
import androidx.compose.foundation.layout.Spacer
import androidx.compose.foundation.layout.fillMaxWidth
import androidx.compose.foundation.layout.padding
import androidx.compose.foundation.layout.size
import androidx.compose.foundation.layout.width
import androidx.compose.foundation.lazy.LazyListScope
import androidx.compose.foundation.lazy.items
import androidx.compose.foundation.rememberScrollState
import androidx.compose.foundation.shape.RoundedCornerShape
import androidx.compose.foundation.verticalScroll
import androidx.compose.material.icons.Icons
import androidx.compose.material.icons.outlined.Add
import androidx.compose.material.icons.outlined.AutoAwesome
import androidx.compose.material.icons.outlined.CheckCircle
import androidx.compose.material.icons.outlined.DeleteOutline
import androidx.compose.material.icons.outlined.Explore
import androidx.compose.material.icons.outlined.Groups
import androidx.compose.material.icons.outlined.OpenInBrowser
import androidx.compose.material.icons.outlined.Public
import androidx.compose.material.icons.outlined.RestartAlt
import androidx.compose.material.icons.outlined.Tune
import androidx.compose.material.icons.outlined.Visibility
import androidx.compose.material.icons.outlined.VisibilityOff
import androidx.compose.material3.AlertDialog
import androidx.compose.material3.Checkbox
import androidx.compose.material3.FilterChip
import androidx.compose.material3.HorizontalDivider
import androidx.compose.material3.Icon
import androidx.compose.material3.IconButton
import androidx.compose.material3.LinearProgressIndicator
import androidx.compose.material3.MaterialTheme
import androidx.compose.material3.OutlinedTextField
import androidx.compose.material3.Surface
import androidx.compose.material3.Switch
import androidx.compose.material3.Text
import androidx.compose.material3.TextButton
import androidx.compose.runtime.Composable
import androidx.compose.runtime.getValue
import androidx.compose.runtime.mutableIntStateOf
import androidx.compose.runtime.mutableStateOf
import androidx.compose.runtime.remember
import androidx.compose.runtime.saveable.rememberSaveable
import androidx.compose.runtime.setValue
import androidx.compose.ui.Alignment
import androidx.compose.ui.Modifier
import androidx.compose.ui.graphics.vector.ImageVector
import androidx.compose.ui.platform.LocalConfiguration
import androidx.compose.ui.platform.LocalContext
import androidx.compose.ui.res.stringResource
import androidx.compose.ui.text.font.FontWeight
import androidx.compose.ui.text.style.TextDecoration
import androidx.compose.ui.text.style.TextOverflow
import androidx.compose.ui.unit.dp
import androidx.core.net.toUri
import com.aliothmoon.maafw.R
import com.aliothmoon.maafw.stats.BUILTIN_CHECKLIST_ITEMS
import com.aliothmoon.maafw.stats.CHECKLIST_MAX_STEPS
import com.aliothmoon.maafw.stats.ChecklistCategory
import com.aliothmoon.maafw.stats.ChecklistResetKind
import com.aliothmoon.maafw.stats.CustomTodoItem
import com.aliothmoon.maafw.stats.DEFAULT_CHECKLIST_SERVER
import com.aliothmoon.maafw.stats.DailyTodoBus
import com.aliothmoon.maafw.stats.DailyTodoSnapshot
import com.aliothmoon.maafw.stats.NeighborCatalog
import com.aliothmoon.maafw.stats.NeighborDailyProgress
import com.aliothmoon.maafw.stats.NeighborFilter
import com.aliothmoon.maafw.stats.NeighborHandbookBus
import com.aliothmoon.maafw.stats.NeighborProfile
import com.aliothmoon.maafw.stats.SettledNeighborsSnapshot
import com.aliothmoon.maafw.stats.TodoCadence
import com.aliothmoon.maafw.stats.isChecklistItemComplete
import com.aliothmoon.maafw.stats.isValidChecklistExternalUrl
import com.aliothmoon.maafw.stats.neighborChecklistItemId
import com.aliothmoon.maafw.stats.resolveChecklistCheckinUrl
import com.aliothmoon.maafw.theme.MaaDesignTokens
import com.aliothmoon.maafw.ui.components.MaaButton
import com.aliothmoon.maafw.ui.components.MaaCard
import com.aliothmoon.maafw.ui.components.MaaOutlinedButton
import java.util.Locale
import timber.log.Timber

internal data class ResolvedChecklistUiItem(
    val id: String,
    val category: ChecklistCategory,
    val title: String,
    val desc: String,
    val maxSteps: Int,
    val resetKind: ChecklistResetKind,
    val isCustom: Boolean,
    val externalUrl: String? = null,
)

/**
 * 判断当前展示范围内（全部分类或单分类筛选）在「隐藏已完成」开启时是否应展示完成态卡片：
 * 仅当展示范围内至少存在 1 项可见条目且已全部完成时返回 `true`，避免单分类全部完成后落入空白。
 */
internal fun shouldShowChecklistAllDone(
    visibleItems: List<ResolvedChecklistUiItem>,
    completedIds: Set<String>,
    activeCategory: ChecklistCategory?,
    hideCompleted: Boolean,
): Boolean {
    if (!hideCompleted) return false
    val shownItems = if (activeCategory == null) {
        visibleItems
    } else {
        visibleItems.filter { it.category == activeCategory }
    }
    return shownItems.isNotEmpty() && shownItems.all { it.id in completedIds }
}

/** #422 / #1862 每日清单、每日/每周待办与邻里入住标记 LazyColumn 面板。 */
@OptIn(ExperimentalLayoutApi::class)
internal fun LazyListScope.dailyTodoSection(
    todoSnapshot: DailyTodoSnapshot,
    neighborsSnapshot: SettledNeighborsSnapshot,
    neighborFilter: NeighborFilter,
    draftTitle: String,
    nowMs: Long,
    onNeighborFilterChange: (NeighborFilter) -> Unit,
    onDraftTitleChange: (String) -> Unit,
) {
    val dailyCountdown = formatResetCountdown(todoSnapshot.dailyCountdownMillis(nowMs))
    val weeklyCountdown = formatResetCountdown(todoSnapshot.weeklyCountdownMillis(nowMs))

    // #1862 四分类每日清单主区块（内置 23 项 + 动态已结识友邻 + 自定义项 + 自动同步 + 自定义弹窗）
    item(key = "daily_checklist_section") {
        DailyChecklistSection(
            todoSnapshot = todoSnapshot,
            neighborsSnapshot = neighborsSnapshot,
            nowMs = nowMs,
        )
    }

    item(key = "todo_header") {
        MaaCard(modifier = Modifier.fillMaxWidth()) {
            Column(
                modifier = Modifier.padding(MaaDesignTokens.Spacing.md),
                verticalArrangement = Arrangement.spacedBy(MaaDesignTokens.Spacing.sm),
            ) {
                Row(
                    modifier = Modifier.fillMaxWidth(),
                    horizontalArrangement = Arrangement.SpaceBetween,
                    verticalAlignment = Alignment.CenterVertically,
                ) {
                    Column {
                        Text(
                            text = "${todoSnapshot.completedCheckboxes} / ${todoSnapshot.totalCheckboxes}",
                            style = MaterialTheme.typography.titleLarge.copy(fontFeatureSettings = "tnum"),
                            fontWeight = FontWeight.Bold,
                        )
                        Text(
                            text = "${stringResource(R.string.daily_todo_reset_daily_fmt, dailyCountdown)} · ${
                                stringResource(R.string.daily_todo_reset_weekly_fmt, weeklyCountdown)
                            }",
                            style = MaterialTheme.typography.labelSmall,
                            color = MaterialTheme.colorScheme.onSurfaceVariant,
                        )
                    }
                    Row(horizontalArrangement = Arrangement.spacedBy(MaaDesignTokens.Spacing.xs)) {
                        MaaOutlinedButton(onClick = { DailyTodoBus.completeAllToday() }) {
                            Text(stringResource(R.string.daily_todo_complete_all))
                        }
                        MaaOutlinedButton(onClick = { DailyTodoBus.resetToday() }) {
                            Text(stringResource(R.string.daily_todo_reset_today))
                        }
                    }
                }
            }
        }
    }

    item(key = "todo_neighbors_header") {
        Text(
            text = stringResource(R.string.daily_todo_neighbors_title),
            style = MaterialTheme.typography.titleSmall,
            fontWeight = FontWeight.SemiBold,
            modifier = Modifier.padding(top = MaaDesignTokens.Spacing.xs),
        )
    }

    if (todoSnapshot.neighborProgress.isEmpty()) {
        item(key = "todo_neighbors_empty") {
            MaaCard(modifier = Modifier.fillMaxWidth()) {
                Text(
                    text = stringResource(R.string.daily_todo_neighbors_empty),
                    style = MaterialTheme.typography.bodyMedium,
                    color = MaterialTheme.colorScheme.onSurfaceVariant,
                    modifier = Modifier.padding(MaaDesignTokens.Spacing.md),
                )
            }
        }
    } else {
        items(items = todoSnapshot.neighborProgress, key = { "todo_nb_${it.neighborId}" }) { progress ->
            NeighborTodoRow(progress)
        }
    }

    item(key = "todo_daily_header") {
        Text(
            text = stringResource(R.string.daily_todo_daily_section),
            style = MaterialTheme.typography.titleSmall,
            fontWeight = FontWeight.SemiBold,
            modifier = Modifier.padding(top = MaaDesignTokens.Spacing.xs),
        )
    }
    items(items = todoSnapshot.dailyItems, key = { "todo_item_${it.id}" }) { item ->
        CustomTodoRow(item)
    }

    item(key = "todo_weekly_header") {
        Text(
            text = stringResource(R.string.daily_todo_weekly_section),
            style = MaterialTheme.typography.titleSmall,
            fontWeight = FontWeight.SemiBold,
            modifier = Modifier.padding(top = MaaDesignTokens.Spacing.xs),
        )
    }
    items(items = todoSnapshot.weeklyItems, key = { "todo_item_${it.id}" }) { item ->
        CustomTodoRow(item)
    }

    item(key = "todo_add_form") {
        MaaCard(modifier = Modifier.fillMaxWidth()) {
            Column(
                modifier = Modifier.padding(MaaDesignTokens.Spacing.md),
                verticalArrangement = Arrangement.spacedBy(MaaDesignTokens.Spacing.sm),
            ) {
                OutlinedTextField(
                    value = draftTitle,
                    onValueChange = onDraftTitleChange,
                    placeholder = { Text(stringResource(R.string.daily_todo_add_hint)) },
                    singleLine = true,
                    modifier = Modifier.fillMaxWidth(),
                )
                Row(horizontalArrangement = Arrangement.spacedBy(MaaDesignTokens.Spacing.sm)) {
                    MaaOutlinedButton(
                        enabled = draftTitle.isNotBlank(),
                        onClick = {
                            if (DailyTodoBus.addCustomItem(draftTitle, TodoCadence.DAILY)) {
                                onDraftTitleChange("")
                            }
                        },
                    ) {
                        Text(stringResource(R.string.daily_todo_add_daily))
                    }
                    MaaOutlinedButton(
                        enabled = draftTitle.isNotBlank(),
                        onClick = {
                            if (DailyTodoBus.addCustomItem(draftTitle, TodoCadence.WEEKLY)) {
                                onDraftTitleChange("")
                            }
                        },
                    ) {
                        Text(stringResource(R.string.daily_todo_add_weekly))
                    }
                }
            }
        }
    }

    item(key = "neighbor_handbook_header") {
        Column(verticalArrangement = Arrangement.spacedBy(MaaDesignTokens.Spacing.xs)) {
            Text(
                text = stringResource(R.string.neighbor_handbook_title),
                style = MaterialTheme.typography.titleSmall,
                fontWeight = FontWeight.SemiBold,
                modifier = Modifier.padding(top = MaaDesignTokens.Spacing.sm),
            )
            FlowRow(
                horizontalArrangement = Arrangement.spacedBy(MaaDesignTokens.Spacing.xs),
                verticalArrangement = Arrangement.spacedBy(MaaDesignTokens.Spacing.xs),
            ) {
                FilterChip(
                    selected = neighborFilter == NeighborFilter.ALL,
                    onClick = { onNeighborFilterChange(NeighborFilter.ALL) },
                    label = { Text(stringResource(R.string.neighbor_filter_all)) },
                )
                FilterChip(
                    selected = neighborFilter == NeighborFilter.SETTLED,
                    onClick = { onNeighborFilterChange(NeighborFilter.SETTLED) },
                    label = { Text(stringResource(R.string.neighbor_filter_settled)) },
                )
                FilterChip(
                    selected = neighborFilter == NeighborFilter.MET,
                    onClick = { onNeighborFilterChange(NeighborFilter.MET) },
                    label = { Text(stringResource(R.string.neighbor_filter_met)) },
                )
                FilterChip(
                    selected = neighborFilter == NeighborFilter.UNMET,
                    onClick = { onNeighborFilterChange(NeighborFilter.UNMET) },
                    label = { Text(stringResource(R.string.neighbor_filter_unmet)) },
                )
            }
        }
    }

    val filteredNeighbors = neighborsSnapshot.filter(neighborFilter)
    items(items = filteredNeighbors, key = { "nb_handbook_${it.id}" }) { profile ->
        NeighborHandbookRow(
            profile = profile,
            isMet = profile.id in neighborsSnapshot.metIds,
            isSettled = profile.id in neighborsSnapshot.settledIds,
        )
    }
}

@OptIn(ExperimentalLayoutApi::class)
@Composable
private fun DailyChecklistSection(
    todoSnapshot: DailyTodoSnapshot,
    neighborsSnapshot: SettledNeighborsSnapshot,
    nowMs: Long,
    server: String = DEFAULT_CHECKLIST_SERVER,
) {
    val context = LocalContext.current
    val checklistCountdown = formatResetCountdown(todoSnapshot.checklistDailyCountdownMillis(nowMs, server))
    var activeCategoryWire by rememberSaveable { mutableStateOf<String?>(null) }
    val activeCategory = remember(activeCategoryWire) { ChecklistCategory.fromWire(activeCategoryWire) }
    var hideCompleted by rememberSaveable { mutableStateOf(false) }
    var customizeOpen by rememberSaveable { mutableStateOf(false) }

    val neighborDailyHint = stringResource(R.string.daily_checklist_neighbor_daily_hint)
    val builtinItems = BUILTIN_CHECKLIST_ITEMS.map { def ->
        ResolvedChecklistUiItem(
            id = def.id,
            category = def.category,
            title = stringResource(builtinTitleRes(def.id)),
            desc = stringResource(builtinDescRes(def.id)),
            maxSteps = def.maxSteps,
            resetKind = def.resetKind,
            isCustom = false,
            externalUrl = if (def.isHoyolabCheckin) resolveChecklistCheckinUrl(server) else null,
        )
    }
    val neighborItems = neighborsSnapshot.catalog
        .filter { it.id in neighborsSnapshot.metIds }
        .map { profile ->
            val gifts = profile.preferredGifts.joinToString(" / ")
            val descText = if (gifts.isNotEmpty()) {
                "$neighborDailyHint · ${stringResource(R.string.daily_todo_gifts_hint, gifts)}"
            } else {
                neighborDailyHint
            }
            ResolvedChecklistUiItem(
                id = neighborChecklistItemId(profile.id),
                category = ChecklistCategory.NEIGHBORS,
                title = localizedNeighborName(profile),
                desc = descText,
                maxSteps = 1,
                resetKind = ChecklistResetKind.SERVER_DAILY,
                isCustom = false,
            )
        }
    val customItems = todoSnapshot.customChecklistItems.map { custom ->
        ResolvedChecklistUiItem(
            id = custom.id,
            category = custom.category,
            title = custom.title,
            desc = custom.desc,
            maxSteps = custom.maxSteps.coerceIn(1, CHECKLIST_MAX_STEPS),
            resetKind = ChecklistResetKind.SERVER_DAILY,
            isCustom = true,
            externalUrl = custom.externalUrl?.takeIf { isValidChecklistExternalUrl(it) },
        )
    }

    val allItems = builtinItems + neighborItems + customItems
    val hiddenIds = todoSnapshot.hiddenChecklistIds
    val visibleItems = allItems.filter { it.id !in hiddenIds }

    val countsById = HashMap<String, Int>(visibleItems.size)
    val completedIds = HashSet<String>(visibleItems.size)
    val autoSyncedIds = HashSet<String>()
    val doneByCategory = HashMap<ChecklistCategory, Int>()
    val totalByCategory = HashMap<ChecklistCategory, Int>()
    var completedCount = 0

    for (item in visibleItems) {
        val count = todoSnapshot.checklistCount(
            itemId = item.id,
            resetKind = item.resetKind,
            server = server,
            nowMs = nowMs,
        )
        countsById[item.id] = count
        if (todoSnapshot.isChecklistAutoSynced(item.id, item.resetKind, server, nowMs)) {
            autoSyncedIds.add(item.id)
        }
        totalByCategory[item.category] = (totalByCategory[item.category] ?: 0) + 1
        if (isChecklistItemComplete(count, item.maxSteps)) {
            completedIds.add(item.id)
            completedCount += 1
            doneByCategory[item.category] = (doneByCategory[item.category] ?: 0) + 1
        }
    }

    val totalCount = visibleItems.size
    val progressRatio = if (totalCount > 0) completedCount.toFloat() / totalCount.toFloat() else 0f
    val allDone = totalCount > 0 && completedCount == totalCount
    val shownCategories = if (activeCategory == null) ChecklistCategory.entries else listOf(activeCategory)

    Column(verticalArrangement = Arrangement.spacedBy(MaaDesignTokens.Spacing.sm)) {
        MaaCard(modifier = Modifier.fillMaxWidth()) {
            Column(
                modifier = Modifier.padding(MaaDesignTokens.Spacing.md),
                verticalArrangement = Arrangement.spacedBy(MaaDesignTokens.Spacing.sm),
            ) {
                Row(
                    modifier = Modifier.fillMaxWidth(),
                    horizontalArrangement = Arrangement.SpaceBetween,
                    verticalAlignment = Alignment.CenterVertically,
                ) {
                    Column(modifier = Modifier.weight(1f)) {
                        Row(
                            verticalAlignment = Alignment.CenterVertically,
                            horizontalArrangement = Arrangement.spacedBy(MaaDesignTokens.Spacing.xs),
                        ) {
                            Text(
                                text = stringResource(R.string.daily_checklist_title),
                                style = MaterialTheme.typography.titleMedium,
                                fontWeight = FontWeight.Bold,
                            )
                            Surface(
                                shape = RoundedCornerShape(999.dp),
                                color = if (allDone) {
                                    MaterialTheme.colorScheme.primaryContainer
                                } else {
                                    MaterialTheme.colorScheme.secondaryContainer
                                },
                            ) {
                                Text(
                                    text = "$completedCount / $totalCount",
                                    style = MaterialTheme.typography.labelMedium.copy(fontFeatureSettings = "tnum"),
                                    fontWeight = FontWeight.Bold,
                                    color = if (allDone) {
                                        MaterialTheme.colorScheme.onPrimaryContainer
                                    } else {
                                        MaterialTheme.colorScheme.onSecondaryContainer
                                    },
                                    modifier = Modifier.padding(
                                        horizontal = MaaDesignTokens.Spacing.sm,
                                        vertical = MaaDesignTokens.Spacing.xxs,
                                    ),
                                )
                            }
                        }
                        Text(
                            text = stringResource(R.string.daily_checklist_reset_countdown_fmt, checklistCountdown),
                            style = MaterialTheme.typography.labelSmall,
                            color = MaterialTheme.colorScheme.onSurfaceVariant,
                        )
                    }
                    Row(horizontalArrangement = Arrangement.spacedBy(MaaDesignTokens.Spacing.xs)) {
                        MaaOutlinedButton(onClick = { customizeOpen = true }) {
                            Icon(
                                imageVector = Icons.Outlined.Tune,
                                contentDescription = null,
                                modifier = Modifier.size(MaaDesignTokens.IconSize.sm),
                            )
                            Spacer(modifier = Modifier.width(MaaDesignTokens.Spacing.xs))
                            Text(stringResource(R.string.daily_checklist_customize))
                        }
                        MaaOutlinedButton(
                            enabled = completedCount > 0,
                            onClick = { DailyTodoBus.resetChecklistToday(server) },
                        ) {
                            Icon(
                                imageVector = Icons.Outlined.RestartAlt,
                                contentDescription = null,
                                modifier = Modifier.size(MaaDesignTokens.IconSize.sm),
                            )
                            Spacer(modifier = Modifier.width(MaaDesignTokens.Spacing.xs))
                            Text(stringResource(R.string.daily_checklist_reset_today))
                        }
                    }
                }

                LinearProgressIndicator(
                    progress = { progressRatio },
                    modifier = Modifier.fillMaxWidth(),
                )

                FlowRow(
                    horizontalArrangement = Arrangement.spacedBy(MaaDesignTokens.Spacing.xs),
                    verticalArrangement = Arrangement.spacedBy(MaaDesignTokens.Spacing.xs),
                ) {
                    FilterChip(
                        selected = activeCategory == null,
                        onClick = { activeCategoryWire = null },
                        label = {
                            Text("${stringResource(R.string.daily_checklist_category_all)} $completedCount/$totalCount")
                        },
                    )
                    for (cat in ChecklistCategory.entries) {
                        val catTotal = totalByCategory[cat] ?: 0
                        if (catTotal == 0 && cat != ChecklistCategory.NEIGHBORS) continue
                        val catDone = doneByCategory[cat] ?: 0
                        FilterChip(
                            selected = activeCategory == cat,
                            onClick = { activeCategoryWire = cat.wire },
                            label = {
                                Text("${stringResource(categoryLabelRes(cat))} $catDone/$catTotal")
                            },
                        )
                    }
                    FilterChip(
                        selected = hideCompleted,
                        onClick = { hideCompleted = !hideCompleted },
                        leadingIcon = {
                            Icon(
                                imageVector = Icons.Outlined.VisibilityOff,
                                contentDescription = null,
                                modifier = Modifier.size(MaaDesignTokens.IconSize.sm),
                            )
                        },
                        label = { Text(stringResource(R.string.daily_checklist_hide_completed)) },
                    )
                }
            }
        }

        if (shouldShowChecklistAllDone(visibleItems, completedIds, activeCategory, hideCompleted)) {
            MaaCard(modifier = Modifier.fillMaxWidth()) {
                Column(
                    modifier = Modifier
                        .fillMaxWidth()
                        .padding(MaaDesignTokens.Spacing.lg),
                    horizontalAlignment = Alignment.CenterHorizontally,
                    verticalArrangement = Arrangement.spacedBy(MaaDesignTokens.Spacing.xs),
                ) {
                    Icon(
                        imageVector = Icons.Outlined.CheckCircle,
                        contentDescription = null,
                        tint = MaterialTheme.colorScheme.primary,
                        modifier = Modifier.size(MaaDesignTokens.IconSize.lg),
                    )
                    Text(
                        text = stringResource(R.string.daily_checklist_all_done_title),
                        style = MaterialTheme.typography.titleSmall,
                        fontWeight = FontWeight.SemiBold,
                    )
                    Text(
                        text = stringResource(R.string.daily_checklist_all_done_hint_fmt, checklistCountdown),
                        style = MaterialTheme.typography.labelSmall,
                        color = MaterialTheme.colorScheme.onSurfaceVariant,
                    )
                }
            }
        } else {
            for (cat in shownCategories) {
                val sectionItems = visibleItems.filter { item ->
                    if (item.category != cat) return@filter false
                    val count = countsById[item.id] ?: 0
                    !hideCompleted || !isChecklistItemComplete(count, item.maxSteps)
                }
                val showNeighborEmpty =
                    cat == ChecklistCategory.NEIGHBORS &&
                        neighborsSnapshot.metIds.isEmpty() &&
                        sectionItems.isEmpty() &&
                        (!hideCompleted || activeCategory == ChecklistCategory.NEIGHBORS)
                if (sectionItems.isEmpty() && !showNeighborEmpty) continue

                val catDone = doneByCategory[cat] ?: 0
                val catTotal = totalByCategory[cat] ?: 0

                Row(
                    modifier = Modifier.padding(top = MaaDesignTokens.Spacing.xs),
                    verticalAlignment = Alignment.CenterVertically,
                    horizontalArrangement = Arrangement.spacedBy(MaaDesignTokens.Spacing.xs),
                ) {
                    Icon(
                        imageVector = categoryIcon(cat),
                        contentDescription = null,
                        tint = MaterialTheme.colorScheme.primary,
                        modifier = Modifier.size(MaaDesignTokens.IconSize.sm),
                    )
                    Text(
                        text = stringResource(categoryLabelRes(cat)),
                        style = MaterialTheme.typography.titleSmall,
                        fontWeight = FontWeight.SemiBold,
                    )
                    Text(
                        text = "$catDone/$catTotal",
                        style = MaterialTheme.typography.labelSmall.copy(fontFeatureSettings = "tnum"),
                        color = MaterialTheme.colorScheme.onSurfaceVariant,
                    )
                }

                if (showNeighborEmpty) {
                    MaaCard(modifier = Modifier.fillMaxWidth()) {
                        Column(
                            modifier = Modifier.padding(MaaDesignTokens.Spacing.md),
                            verticalArrangement = Arrangement.spacedBy(MaaDesignTokens.Spacing.xs),
                        ) {
                            Text(
                                text = stringResource(R.string.daily_checklist_no_owned_neighbors_title),
                                style = MaterialTheme.typography.bodyMedium,
                                fontWeight = FontWeight.Medium,
                            )
                            Text(
                                text = stringResource(R.string.daily_checklist_no_owned_neighbors_hint),
                                style = MaterialTheme.typography.labelSmall,
                                color = MaterialTheme.colorScheme.onSurfaceVariant,
                            )
                        }
                    }
                } else {
                    for (item in sectionItems) {
                        ChecklistItemCard(
                            item = item,
                            count = countsById[item.id] ?: 0,
                            autoSynced = item.id in autoSyncedIds,
                            onToggle = {
                                DailyTodoBus.toggleChecklistItem(
                                    itemId = item.id,
                                    maxSteps = item.maxSteps,
                                    resetKind = item.resetKind,
                                    server = server,
                                )
                            },
                            onClickStep = { step ->
                                DailyTodoBus.clickChecklistStep(
                                    itemId = item.id,
                                    stepNumber = step,
                                    maxSteps = item.maxSteps,
                                    resetKind = item.resetKind,
                                    server = server,
                                )
                            },
                            onOpenExternal = { url -> openChecklistExternalUrl(context, url) },
                        )
                    }
                }
            }
        }
    }

    if (customizeOpen) {
        CustomizeChecklistDialog(
            items = allItems,
            hiddenIds = hiddenIds,
            autoSyncTasks = todoSnapshot.autoSyncTasks,
            onDismiss = { customizeOpen = false },
            onToggleAutoSync = { DailyTodoBus.setAutoSyncTasks(it) },
            onToggleHidden = { DailyTodoBus.toggleChecklistHidden(it) },
            onShowAll = { DailyTodoBus.showAllChecklistItems() },
            onAddCustom = { title, desc, category, maxSteps, url ->
                DailyTodoBus.addCustomChecklistItem(
                    title = title,
                    desc = desc,
                    category = category,
                    maxSteps = maxSteps,
                    externalUrl = url,
                ) != null
            },
            onRemoveCustom = { DailyTodoBus.removeCustomChecklistItem(it) },
        )
    }
}

@OptIn(ExperimentalLayoutApi::class)
@Composable
private fun ChecklistItemCard(
    item: ResolvedChecklistUiItem,
    count: Int,
    autoSynced: Boolean,
    onToggle: () -> Unit,
    onClickStep: (Int) -> Unit,
    onOpenExternal: (String) -> Unit,
) {
    val completed = isChecklistItemComplete(count, item.maxSteps)
    MaaCard(modifier = Modifier.fillMaxWidth()) {
        Row(
            modifier = Modifier
                .fillMaxWidth()
                .padding(horizontal = MaaDesignTokens.Spacing.md, vertical = MaaDesignTokens.Spacing.sm),
            horizontalArrangement = Arrangement.spacedBy(MaaDesignTokens.Spacing.sm),
            verticalAlignment = Alignment.CenterVertically,
        ) {
            Column(
                modifier = Modifier
                    .weight(1f)
                    .clickable(onClick = onToggle),
                verticalArrangement = Arrangement.spacedBy(MaaDesignTokens.Spacing.xxs),
            ) {
                FlowRow(
                    horizontalArrangement = Arrangement.spacedBy(MaaDesignTokens.Spacing.xs),
                    verticalArrangement = Arrangement.spacedBy(MaaDesignTokens.Spacing.xxs),
                ) {
                    Text(
                        text = item.title,
                        style = MaterialTheme.typography.bodyMedium,
                        fontWeight = FontWeight.Medium,
                        textDecoration = if (completed) TextDecoration.LineThrough else TextDecoration.None,
                        color = if (completed) {
                            MaterialTheme.colorScheme.onSurfaceVariant
                        } else {
                            MaterialTheme.colorScheme.onSurface
                        },
                    )
                    if (autoSynced && completed) {
                        Surface(
                            shape = RoundedCornerShape(999.dp),
                            color = MaterialTheme.colorScheme.tertiaryContainer,
                        ) {
                            Row(
                                modifier = Modifier.padding(
                                    horizontal = MaaDesignTokens.Spacing.xs,
                                    vertical = MaaDesignTokens.Spacing.xxs,
                                ),
                                verticalAlignment = Alignment.CenterVertically,
                                horizontalArrangement = Arrangement.spacedBy(MaaDesignTokens.Spacing.xxs),
                            ) {
                                Icon(
                                    imageVector = Icons.Outlined.AutoAwesome,
                                    contentDescription = null,
                                    tint = MaterialTheme.colorScheme.onTertiaryContainer,
                                    modifier = Modifier.size(MaaDesignTokens.IconSize.xs),
                                )
                                Text(
                                    text = stringResource(R.string.daily_checklist_auto_synced_badge),
                                    style = MaterialTheme.typography.labelSmall,
                                    color = MaterialTheme.colorScheme.onTertiaryContainer,
                                )
                            }
                        }
                    }
                }
                if (item.desc.isNotBlank()) {
                    Text(
                        text = item.desc,
                        style = MaterialTheme.typography.labelSmall,
                        color = MaterialTheme.colorScheme.onSurfaceVariant,
                    )
                }
            }

            Row(
                horizontalArrangement = Arrangement.spacedBy(MaaDesignTokens.Spacing.xs),
                verticalAlignment = Alignment.CenterVertically,
            ) {
                if (!item.externalUrl.isNullOrBlank()) {
                    TextButton(onClick = { onOpenExternal(item.externalUrl) }) {
                        Text(stringResource(R.string.daily_checklist_open_external))
                        Spacer(modifier = Modifier.width(MaaDesignTokens.Spacing.xxs))
                        Icon(
                            imageVector = Icons.Outlined.OpenInBrowser,
                            contentDescription = null,
                            modifier = Modifier.size(MaaDesignTokens.IconSize.sm),
                        )
                    }
                }

                if (item.maxSteps > 1) {
                    Row(horizontalArrangement = Arrangement.spacedBy(MaaDesignTokens.Spacing.xs)) {
                        for (step in 1..item.maxSteps) {
                            val filled = count >= step
                            Surface(
                                onClick = { onClickStep(step) },
                                shape = RoundedCornerShape(MaaDesignTokens.CornerRadius.inner),
                                color = if (filled) {
                                    MaterialTheme.colorScheme.primary
                                } else {
                                    MaterialTheme.colorScheme.surfaceVariant
                                },
                                border = if (filled) {
                                    null
                                } else {
                                    BorderStroke(
                                        MaaDesignTokens.Separator.thickness,
                                        MaterialTheme.colorScheme.outline,
                                    )
                                },
                            ) {
                                Box(
                                    modifier = Modifier.size(28.dp),
                                    contentAlignment = Alignment.Center,
                                ) {
                                    Text(
                                        text = step.toString(),
                                        style = MaterialTheme.typography.labelMedium.copy(fontFeatureSettings = "tnum"),
                                        fontWeight = FontWeight.Bold,
                                        color = if (filled) {
                                            MaterialTheme.colorScheme.onPrimary
                                        } else {
                                            MaterialTheme.colorScheme.onSurfaceVariant
                                        },
                                    )
                                }
                            }
                        }
                    }
                } else {
                    Checkbox(
                        checked = completed,
                        onCheckedChange = { onToggle() },
                    )
                }
            }
        }
    }
}

@OptIn(ExperimentalLayoutApi::class)
@Composable
private fun CustomizeChecklistDialog(
    items: List<ResolvedChecklistUiItem>,
    hiddenIds: Set<String>,
    autoSyncTasks: Boolean,
    onDismiss: () -> Unit,
    onToggleAutoSync: (Boolean) -> Unit,
    onToggleHidden: (String) -> Unit,
    onShowAll: () -> Unit,
    onAddCustom: (String, String, ChecklistCategory, Int, String?) -> Boolean,
    onRemoveCustom: (String) -> Unit,
) {
    var draftTitle by rememberSaveable { mutableStateOf("") }
    var draftDesc by rememberSaveable { mutableStateOf("") }
    var draftCategoryWire by rememberSaveable { mutableStateOf(ChecklistCategory.QUICK.wire) }
    val draftCategory = ChecklistCategory.fromWire(draftCategoryWire) ?: ChecklistCategory.QUICK
    var draftSteps by rememberSaveable { mutableIntStateOf(1) }
    var draftUrl by rememberSaveable { mutableStateOf("") }
    var urlError by rememberSaveable { mutableStateOf(false) }
    var saveError by rememberSaveable { mutableStateOf(false) }

    AlertDialog(
        onDismissRequest = onDismiss,
        title = { Text(stringResource(R.string.daily_checklist_customize_title)) },
        text = {
            Column(
                modifier = Modifier
                    .fillMaxWidth()
                    .verticalScroll(rememberScrollState()),
                verticalArrangement = Arrangement.spacedBy(MaaDesignTokens.Spacing.md),
            ) {
                Text(
                    text = stringResource(R.string.daily_checklist_customize_desc),
                    style = MaterialTheme.typography.bodySmall,
                    color = MaterialTheme.colorScheme.onSurfaceVariant,
                )

                // 自动任务联动开关
                Row(
                    modifier = Modifier.fillMaxWidth(),
                    horizontalArrangement = Arrangement.SpaceBetween,
                    verticalAlignment = Alignment.CenterVertically,
                ) {
                    Column(modifier = Modifier.weight(1f)) {
                        Text(
                            text = stringResource(R.string.daily_checklist_auto_sync_label),
                            style = MaterialTheme.typography.bodyMedium,
                            fontWeight = FontWeight.Medium,
                        )
                        Text(
                            text = stringResource(R.string.daily_checklist_auto_sync_hint),
                            style = MaterialTheme.typography.labelSmall,
                            color = MaterialTheme.colorScheme.onSurfaceVariant,
                        )
                    }
                    Spacer(modifier = Modifier.width(MaaDesignTokens.Spacing.sm))
                    Switch(
                        checked = autoSyncTasks,
                        onCheckedChange = onToggleAutoSync,
                    )
                }

                HorizontalDivider()

                // 添加自定义清单项表单
                Column(verticalArrangement = Arrangement.spacedBy(MaaDesignTokens.Spacing.xs)) {
                    Text(
                        text = stringResource(R.string.daily_checklist_add_custom_title),
                        style = MaterialTheme.typography.titleSmall,
                        fontWeight = FontWeight.SemiBold,
                    )
                    OutlinedTextField(
                        value = draftTitle,
                        onValueChange = {
                            draftTitle = it.take(60)
                            if (saveError) saveError = false
                        },
                        label = { Text(stringResource(R.string.daily_checklist_custom_name_label)) },
                        placeholder = { Text(stringResource(R.string.daily_checklist_custom_name_placeholder)) },
                        singleLine = true,
                        modifier = Modifier.fillMaxWidth(),
                    )
                    OutlinedTextField(
                        value = draftDesc,
                        onValueChange = {
                            draftDesc = it.take(100)
                            if (saveError) saveError = false
                        },
                        label = { Text(stringResource(R.string.daily_checklist_custom_desc_label)) },
                        placeholder = { Text(stringResource(R.string.daily_checklist_custom_desc_placeholder)) },
                        singleLine = true,
                        modifier = Modifier.fillMaxWidth(),
                    )
                    Text(
                        text = stringResource(R.string.daily_checklist_custom_category_label),
                        style = MaterialTheme.typography.labelSmall,
                        color = MaterialTheme.colorScheme.onSurfaceVariant,
                    )
                    FlowRow(
                        horizontalArrangement = Arrangement.spacedBy(MaaDesignTokens.Spacing.xs),
                        verticalArrangement = Arrangement.spacedBy(MaaDesignTokens.Spacing.xs),
                    ) {
                        for (cat in ChecklistCategory.entries) {
                            FilterChip(
                                selected = draftCategory == cat,
                                onClick = {
                                    draftCategoryWire = cat.wire
                                    if (saveError) saveError = false
                                },
                                label = { Text(stringResource(categoryLabelRes(cat))) },
                            )
                        }
                    }
                    Text(
                        text = stringResource(R.string.daily_checklist_custom_steps_label),
                        style = MaterialTheme.typography.labelSmall,
                        color = MaterialTheme.colorScheme.onSurfaceVariant,
                    )
                    FlowRow(
                        horizontalArrangement = Arrangement.spacedBy(MaaDesignTokens.Spacing.xs),
                        verticalArrangement = Arrangement.spacedBy(MaaDesignTokens.Spacing.xs),
                    ) {
                        for (n in 1..CHECKLIST_MAX_STEPS) {
                            FilterChip(
                                selected = draftSteps == n,
                                onClick = {
                                    draftSteps = n
                                    if (saveError) saveError = false
                                },
                                label = { Text(stringResource(R.string.daily_checklist_custom_steps_option_fmt, n)) },
                            )
                        }
                    }
                    OutlinedTextField(
                        value = draftUrl,
                        onValueChange = {
                            draftUrl = it
                            if (urlError) urlError = false
                            if (saveError) saveError = false
                        },
                        label = { Text(stringResource(R.string.daily_checklist_custom_url_label)) },
                        placeholder = { Text(stringResource(R.string.daily_checklist_custom_url_placeholder)) },
                        isError = urlError,
                        supportingText = if (urlError) {
                            { Text(stringResource(R.string.daily_checklist_custom_url_invalid)) }
                        } else {
                            null
                        },
                        singleLine = true,
                        modifier = Modifier.fillMaxWidth(),
                    )
                    if (saveError) {
                        Text(
                            text = stringResource(R.string.daily_checklist_save_failed),
                            style = MaterialTheme.typography.labelSmall,
                            color = MaterialTheme.colorScheme.error,
                        )
                    }
                    MaaButton(
                        enabled = draftTitle.isNotBlank(),
                        onClick = {
                            val cleanTitle = draftTitle.trim()
                            if (cleanTitle.isEmpty()) return@MaaButton
                            val cleanUrl = draftUrl.trim()
                            if (cleanUrl.isNotEmpty() && !isValidChecklistExternalUrl(cleanUrl)) {
                                urlError = true
                                saveError = false
                                return@MaaButton
                            }
                            urlError = false
                            val saved = onAddCustom(
                                cleanTitle,
                                draftDesc.trim(),
                                draftCategory,
                                draftSteps,
                                cleanUrl.ifEmpty { null },
                            )
                            if (saved) {
                                saveError = false
                                draftTitle = ""
                                draftDesc = ""
                                draftSteps = 1
                                draftUrl = ""
                            } else {
                                saveError = true
                            }
                        },
                        modifier = Modifier.fillMaxWidth(),
                    ) {
                        Icon(
                            imageVector = Icons.Outlined.Add,
                            contentDescription = null,
                            modifier = Modifier.size(MaaDesignTokens.IconSize.sm),
                        )
                        Spacer(modifier = Modifier.width(MaaDesignTokens.Spacing.xs))
                        Text(stringResource(R.string.daily_checklist_add_custom_button))
                    }
                }

                HorizontalDivider()

                // 显示与隐藏管理（含恢复全部与删除自定义项）
                Column(verticalArrangement = Arrangement.spacedBy(MaaDesignTokens.Spacing.xs)) {
                    Row(
                        modifier = Modifier.fillMaxWidth(),
                        horizontalArrangement = Arrangement.SpaceBetween,
                        verticalAlignment = Alignment.CenterVertically,
                    ) {
                        Text(
                            text = stringResource(R.string.daily_checklist_manage_visibility_title),
                            style = MaterialTheme.typography.titleSmall,
                            fontWeight = FontWeight.SemiBold,
                        )
                        if (hiddenIds.isNotEmpty()) {
                            TextButton(onClick = onShowAll) {
                                Text(stringResource(R.string.daily_checklist_show_all_items_fmt, hiddenIds.size))
                            }
                        }
                    }

                    for (cat in ChecklistCategory.entries) {
                        val catItems = items.filter { it.category == cat }
                        if (catItems.isEmpty() && cat != ChecklistCategory.NEIGHBORS) continue
                        Text(
                            text = "${stringResource(categoryLabelRes(cat))} (${catItems.size})",
                            style = MaterialTheme.typography.labelMedium,
                            fontWeight = FontWeight.SemiBold,
                            color = MaterialTheme.colorScheme.onSurfaceVariant,
                            modifier = Modifier.padding(top = MaaDesignTokens.Spacing.xs),
                        )
                        if (catItems.isEmpty()) {
                            Text(
                                text = stringResource(R.string.daily_checklist_no_owned_neighbors_hint),
                                style = MaterialTheme.typography.labelSmall,
                                color = MaterialTheme.colorScheme.onSurfaceVariant,
                            )
                        } else {
                            for (item in catItems) {
                                val hidden = item.id in hiddenIds
                                Row(
                                    modifier = Modifier.fillMaxWidth(),
                                    horizontalArrangement = Arrangement.SpaceBetween,
                                    verticalAlignment = Alignment.CenterVertically,
                                ) {
                                    Text(
                                        text = item.title,
                                        style = MaterialTheme.typography.bodySmall,
                                        maxLines = 1,
                                        overflow = TextOverflow.Ellipsis,
                                        textDecoration = if (hidden) TextDecoration.LineThrough else TextDecoration.None,
                                        color = if (hidden) {
                                            MaterialTheme.colorScheme.onSurfaceVariant
                                        } else {
                                            MaterialTheme.colorScheme.onSurface
                                        },
                                        modifier = Modifier.weight(1f),
                                    )
                                    Row(verticalAlignment = Alignment.CenterVertically) {
                                        IconButton(onClick = { onToggleHidden(item.id) }) {
                                            Icon(
                                                imageVector = if (hidden) {
                                                    Icons.Outlined.VisibilityOff
                                                } else {
                                                    Icons.Outlined.Visibility
                                                },
                                                contentDescription = stringResource(
                                                    if (hidden) {
                                                        R.string.daily_checklist_show_item_fmt
                                                    } else {
                                                        R.string.daily_checklist_hide_item_fmt
                                                    },
                                                    item.title,
                                                ),
                                                modifier = Modifier.size(MaaDesignTokens.IconSize.md),
                                            )
                                        }
                                        if (item.isCustom) {
                                            IconButton(onClick = { onRemoveCustom(item.id) }) {
                                                Icon(
                                                    imageVector = Icons.Outlined.DeleteOutline,
                                                    contentDescription = stringResource(
                                                        R.string.daily_checklist_delete_custom_item_fmt,
                                                        item.title,
                                                    ),
                                                    tint = MaterialTheme.colorScheme.error,
                                                    modifier = Modifier.size(MaaDesignTokens.IconSize.md),
                                                )
                                            }
                                        }
                                    }
                                }
                            }
                        }
                    }
                }
            }
        },
        confirmButton = {
            TextButton(onClick = onDismiss) {
                Text(stringResource(R.string.daily_checklist_done))
            }
        },
    )
}

private fun openChecklistExternalUrl(context: Context, rawUrl: String) {
    val trimmed = rawUrl.trim()
    if (!isValidChecklistExternalUrl(trimmed)) return
    val intent = Intent(Intent.ACTION_VIEW, trimmed.toUri()).addFlags(Intent.FLAG_ACTIVITY_NEW_TASK)
    runCatching { context.startActivity(intent) }
        .onFailure { Timber.w(it, "No activity handles daily checklist URL %s", trimmed) }
}

private fun categoryIcon(category: ChecklistCategory): ImageVector = when (category) {
    ChecklistCategory.QUICK -> Icons.Outlined.AutoAwesome
    ChecklistCategory.PLANET -> Icons.Outlined.Public
    ChecklistCategory.NEIGHBORS -> Icons.Outlined.Groups
    ChecklistCategory.EXTRA -> Icons.Outlined.Explore
}

@StringRes
private fun categoryLabelRes(category: ChecklistCategory): Int = when (category) {
    ChecklistCategory.QUICK -> R.string.daily_checklist_category_quick
    ChecklistCategory.PLANET -> R.string.daily_checklist_category_planet
    ChecklistCategory.NEIGHBORS -> R.string.daily_checklist_category_neighbors
    ChecklistCategory.EXTRA -> R.string.daily_checklist_category_extra
}

@StringRes
private fun builtinTitleRes(itemId: String): Int = when (itemId) {
    "buy_star_anchors" -> R.string.daily_checklist_item_buy_star_anchors_title
    "daily_footprints" -> R.string.daily_checklist_item_daily_footprints_title
    "event_rewards" -> R.string.daily_checklist_item_event_rewards_title
    "star_orders" -> R.string.daily_checklist_item_star_orders_title
    "hoyolab_checkin" -> R.string.daily_checklist_item_hoyolab_checkin_title
    "check_mailbox" -> R.string.daily_checklist_item_check_mailbox_title
    "monthly_card" -> R.string.daily_checklist_item_monthly_card_title
    "claim_omnidex" -> R.string.daily_checklist_item_claim_omnidex_title
    "water_crops_flowers" -> R.string.daily_checklist_item_water_crops_flowers_title
    "gather_wood_ore_mound" -> R.string.daily_checklist_item_gather_wood_ore_mound_title
    "check_crop_prices" -> R.string.daily_checklist_item_check_crop_prices_title
    "glenn_shop" -> R.string.daily_checklist_item_glenn_shop_title
    "fertilizer_compost" -> R.string.daily_checklist_item_fertilizer_compost_title
    "flower_breeding" -> R.string.daily_checklist_item_flower_breeding_title
    "beachcombing_patrol" -> R.string.daily_checklist_item_beachcombing_patrol_title
    "daily_cooking_proficiency" -> R.string.daily_checklist_item_daily_cooking_proficiency_title
    "craft_furniture_gifts" -> R.string.daily_checklist_item_craft_furniture_gifts_title
    "starsea_voyage" -> R.string.daily_checklist_item_starsea_voyage_title
    "fishing_session" -> R.string.daily_checklist_item_fishing_session_title
    "bug_catching" -> R.string.daily_checklist_item_bug_catching_title
    "galactic_bazaar" -> R.string.daily_checklist_item_galactic_bazaar_title
    "visit_friends" -> R.string.daily_checklist_item_visit_friends_title
    "friend_market_buy" -> R.string.daily_checklist_item_friend_market_buy_title
    else -> R.string.daily_checklist_title
}

@StringRes
private fun builtinDescRes(itemId: String): Int = when (itemId) {
    "buy_star_anchors" -> R.string.daily_checklist_item_buy_star_anchors_desc
    "daily_footprints" -> R.string.daily_checklist_item_daily_footprints_desc
    "event_rewards" -> R.string.daily_checklist_item_event_rewards_desc
    "star_orders" -> R.string.daily_checklist_item_star_orders_desc
    "hoyolab_checkin" -> R.string.daily_checklist_item_hoyolab_checkin_desc
    "check_mailbox" -> R.string.daily_checklist_item_check_mailbox_desc
    "monthly_card" -> R.string.daily_checklist_item_monthly_card_desc
    "claim_omnidex" -> R.string.daily_checklist_item_claim_omnidex_desc
    "water_crops_flowers" -> R.string.daily_checklist_item_water_crops_flowers_desc
    "gather_wood_ore_mound" -> R.string.daily_checklist_item_gather_wood_ore_mound_desc
    "check_crop_prices" -> R.string.daily_checklist_item_check_crop_prices_desc
    "glenn_shop" -> R.string.daily_checklist_item_glenn_shop_desc
    "fertilizer_compost" -> R.string.daily_checklist_item_fertilizer_compost_desc
    "flower_breeding" -> R.string.daily_checklist_item_flower_breeding_desc
    "beachcombing_patrol" -> R.string.daily_checklist_item_beachcombing_patrol_desc
    "daily_cooking_proficiency" -> R.string.daily_checklist_item_daily_cooking_proficiency_desc
    "craft_furniture_gifts" -> R.string.daily_checklist_item_craft_furniture_gifts_desc
    "starsea_voyage" -> R.string.daily_checklist_item_starsea_voyage_desc
    "fishing_session" -> R.string.daily_checklist_item_fishing_session_desc
    "bug_catching" -> R.string.daily_checklist_item_bug_catching_desc
    "galactic_bazaar" -> R.string.daily_checklist_item_galactic_bazaar_desc
    "visit_friends" -> R.string.daily_checklist_item_visit_friends_desc
    "friend_market_buy" -> R.string.daily_checklist_item_friend_market_buy_desc
    else -> R.string.daily_checklist_customize_desc
}

@Composable
private fun NeighborTodoRow(progress: NeighborDailyProgress) {
    val profile = NeighborCatalog.byId[progress.neighborId]
    val displayName = profile?.let { localizedNeighborName(it) } ?: progress.neighborId
    val gifts = profile?.preferredGifts.orEmpty().joinToString(" / ")

    MaaCard(modifier = Modifier.fillMaxWidth()) {
        Row(
            modifier = Modifier
                .fillMaxWidth()
                .padding(horizontal = MaaDesignTokens.Spacing.md, vertical = MaaDesignTokens.Spacing.sm),
            horizontalArrangement = Arrangement.SpaceBetween,
            verticalAlignment = Alignment.CenterVertically,
        ) {
            Column(modifier = Modifier.weight(1f)) {
                Text(
                    text = displayName,
                    style = MaterialTheme.typography.bodyLarge,
                    fontWeight = FontWeight.Medium,
                )
                if (gifts.isNotEmpty()) {
                    Text(
                        text = stringResource(R.string.daily_todo_gifts_hint, gifts),
                        style = MaterialTheme.typography.labelSmall,
                        color = MaterialTheme.colorScheme.onSurfaceVariant,
                    )
                }
            }
            Row(verticalAlignment = Alignment.CenterVertically) {
                Checkbox(
                    checked = progress.talked,
                    onCheckedChange = { DailyTodoBus.toggleNeighborTalked(progress.neighborId) },
                )
                Text(stringResource(R.string.daily_todo_talked), style = MaterialTheme.typography.labelMedium)
                Checkbox(
                    checked = progress.gifted,
                    onCheckedChange = { DailyTodoBus.toggleNeighborGifted(progress.neighborId) },
                )
                Text(stringResource(R.string.daily_todo_gifted), style = MaterialTheme.typography.labelMedium)
            }
        }
    }
}

@Composable
private fun CustomTodoRow(item: CustomTodoItem) {
    MaaCard(modifier = Modifier.fillMaxWidth()) {
        Row(
            modifier = Modifier
                .fillMaxWidth()
                .padding(horizontal = MaaDesignTokens.Spacing.sm, vertical = MaaDesignTokens.Spacing.xs),
            verticalAlignment = Alignment.CenterVertically,
            horizontalArrangement = Arrangement.SpaceBetween,
        ) {
            Row(
                verticalAlignment = Alignment.CenterVertically,
                modifier = Modifier.weight(1f),
            ) {
                Checkbox(
                    checked = item.completed,
                    onCheckedChange = { DailyTodoBus.toggleTodoItem(item.id) },
                )
                Text(
                    text = localizedTodoTitle(item),
                    style = MaterialTheme.typography.bodyMedium,
                    textDecoration = if (item.completed) TextDecoration.LineThrough else TextDecoration.None,
                    color = if (item.completed) {
                        MaterialTheme.colorScheme.onSurfaceVariant
                    } else {
                        MaterialTheme.colorScheme.onSurface
                    },
                )
            }
            if (!item.isDefaultTemplate) {
                TextButton(onClick = { DailyTodoBus.deleteItem(item.id) }) {
                    Text(stringResource(R.string.daily_todo_delete))
                }
            }
        }
    }
}

@Composable
private fun NeighborHandbookRow(
    profile: NeighborProfile,
    isMet: Boolean,
    isSettled: Boolean,
) {
    MaaCard(modifier = Modifier.fillMaxWidth()) {
        Row(
            modifier = Modifier
                .fillMaxWidth()
                .padding(horizontal = MaaDesignTokens.Spacing.md, vertical = MaaDesignTokens.Spacing.sm),
            horizontalArrangement = Arrangement.SpaceBetween,
            verticalAlignment = Alignment.CenterVertically,
        ) {
            Column(modifier = Modifier.weight(1f)) {
                Text(
                    text = localizedNeighborName(profile),
                    style = MaterialTheme.typography.bodyLarge,
                    fontWeight = FontWeight.Medium,
                )
                if (profile.preferredGifts.isNotEmpty()) {
                    Text(
                        text = stringResource(R.string.daily_todo_gifts_hint, profile.preferredGifts.joinToString(" / ")),
                        style = MaterialTheme.typography.labelSmall,
                        color = MaterialTheme.colorScheme.onSurfaceVariant,
                    )
                }
            }
            Row(horizontalArrangement = Arrangement.spacedBy(MaaDesignTokens.Spacing.xs)) {
                FilterChip(
                    selected = isMet,
                    onClick = { NeighborHandbookBus.setMet(profile.id, !isMet) },
                    label = { Text(stringResource(R.string.neighbor_badge_met)) },
                )
                FilterChip(
                    selected = isSettled,
                    onClick = { NeighborHandbookBus.setSettled(profile.id, !isSettled) },
                    label = { Text(stringResource(R.string.neighbor_badge_settled)) },
                )
            }
        }
    }
}

@Composable
private fun localizedTodoTitle(item: CustomTodoItem): String {
    return when (item.id) {
        "tpl_daily_mail" -> stringResource(R.string.daily_todo_tpl_mail)
        "tpl_daily_footprints" -> stringResource(R.string.daily_todo_tpl_footprints)
        "tpl_daily_glenn_sell" -> stringResource(R.string.daily_todo_tpl_glenn_sell)
        "tpl_weekly_bazaar" -> stringResource(R.string.daily_todo_tpl_weekly_bazaar)
        else -> item.title
    }
}

@Composable
private fun localizedNeighborName(profile: NeighborProfile): String {
    val locales = LocalConfiguration.current.locales
    val locale = if (!locales.isEmpty) locales.get(0) else Locale.getDefault()
    return when {
        locale.language.equals("en", ignoreCase = true) -> profile.nameEn
        locale.country.equals("TW", ignoreCase = true) || locale.country.equals("HK", ignoreCase = true) -> profile.nameTw
        else -> profile.nameZh
    }
}

private fun formatResetCountdown(millis: Long): String {
    val totalMinutes = (millis / 60_000L).coerceAtLeast(0L)
    val days = totalMinutes / (60L * 24L)
    val hours = (totalMinutes % (60L * 24L)) / 60L
    val mins = totalMinutes % 60L
    return if (days > 0L) {
        "${days}d ${hours}h"
    } else {
        "${hours}h ${mins}m"
    }
}
