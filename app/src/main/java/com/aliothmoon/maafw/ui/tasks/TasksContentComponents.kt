package com.aliothmoon.maafw.ui.tasks

import androidx.compose.foundation.BorderStroke
import androidx.compose.foundation.layout.Arrangement
import androidx.compose.foundation.layout.Box
import androidx.compose.foundation.layout.Column
import androidx.compose.foundation.layout.PaddingValues
import androidx.compose.foundation.layout.Row
import androidx.compose.foundation.layout.Spacer
import androidx.compose.foundation.layout.fillMaxHeight
import androidx.compose.foundation.layout.fillMaxWidth
import androidx.compose.foundation.layout.height
import androidx.compose.foundation.layout.padding
import androidx.compose.foundation.layout.size
import androidx.compose.foundation.layout.width
import androidx.compose.foundation.lazy.LazyColumn
import androidx.compose.foundation.lazy.items
import androidx.compose.foundation.lazy.rememberLazyListState
import androidx.compose.foundation.shape.RoundedCornerShape
import androidx.compose.material.icons.Icons
import androidx.compose.material.icons.outlined.Add
import androidx.compose.material.icons.outlined.AddTask
import androidx.compose.material.icons.outlined.FilterList
import androidx.compose.material.icons.outlined.Layers
import androidx.compose.material.icons.outlined.UnfoldMore
import androidx.compose.material3.AlertDialog
import androidx.compose.material3.ButtonDefaults
import androidx.compose.material3.FilledTonalButton
import androidx.compose.material3.Icon
import androidx.compose.material3.LocalMinimumInteractiveComponentSize
import androidx.compose.material3.MaterialTheme
import androidx.compose.material3.OutlinedTextField
import androidx.compose.material3.Text
import androidx.compose.material3.TextButton
import androidx.compose.runtime.Composable
import androidx.compose.runtime.CompositionLocalProvider
import androidx.compose.runtime.getValue
import androidx.compose.runtime.mutableStateOf
import androidx.compose.runtime.remember
import androidx.compose.runtime.rememberUpdatedState
import androidx.compose.runtime.saveable.rememberSaveable
import androidx.compose.runtime.setValue
import androidx.compose.ui.Alignment
import androidx.compose.ui.Modifier
import androidx.compose.ui.graphics.Color
import androidx.compose.ui.graphics.vector.ImageVector
import androidx.compose.ui.res.stringResource
import androidx.compose.ui.text.TextRange
import androidx.compose.ui.text.input.TextFieldValue
import androidx.compose.ui.text.style.TextOverflow
import androidx.compose.ui.unit.Dp
import androidx.compose.ui.unit.dp
import com.aliothmoon.maafw.R
import com.aliothmoon.maafw.config.StartAppServerMismatch
import com.aliothmoon.maafw.domain.RemoteBackend
import com.aliothmoon.maafw.domain.ResolvedConfiguredTask
import com.aliothmoon.maafw.domain.ResolvedRunConfiguration
import com.aliothmoon.maafw.domain.RunMode
import com.aliothmoon.maafw.domain.TaskCatalogGroup
import com.aliothmoon.maafw.domain.TaskMaturityFilter
import com.aliothmoon.maafw.domain.countTaskMaturities
import com.aliothmoon.maafw.domain.requiresExperimentalGuardrail
import com.aliothmoon.maafw.domain.uniqueCopyLabel
import com.aliothmoon.maafw.runner.RunLogSnapshot
import com.aliothmoon.maafw.runner.RunLogTaskStatus
import com.aliothmoon.maafw.runner.groupRunLog
import com.aliothmoon.maafw.session.SessionIntent
import com.aliothmoon.maafw.telemetry.RunDiagnosticReport
import com.aliothmoon.maafw.telemetry.RunTaskDiagnostic
import com.aliothmoon.maafw.theme.MaaDesignTokens
import com.aliothmoon.maafw.theme.MaaIcons
import com.aliothmoon.maafw.theme.MaaTheme
import com.aliothmoon.maafw.theme.MaaTone
import com.aliothmoon.maafw.theme.OpaqueTheme
import com.aliothmoon.maafw.theme.isPureBlackSurface
import com.aliothmoon.maafw.ui.components.MaaEmptyState
import com.aliothmoon.maafw.ui.components.MaaOutlinedButton
import com.aliothmoon.maafw.ui.components.MaaSelectableCard
import sh.calvin.reorderable.ReorderableItem
import sh.calvin.reorderable.rememberReorderableLazyListState
import java.util.Locale

data class TaskGroupMeta(
    val key: String,
    val label: String,
    val tone: MaaTone,
    val isUngrouped: Boolean = false,
)

data class TaskLastRunInfo(
    val status: RunLogTaskStatus,
    val durationMs: Long? = null,
    val errorCode: String? = null,
    val errorMessage: String? = null,
)

enum class TaskExecutionModeBadge {
    VIRTUAL_DISPLAY,
    FOREGROUND,
    ACCESSIBILITY_FALLBACK,
}

internal const val GROUP_KEY_GAME_CONTROL = "game_control"
internal const val GROUP_KEY_ROUTINE = "routine"
internal const val GROUP_KEY_PERIODIC = "periodic"
internal const val GROUP_KEY_GATHERING = "gathering"
internal const val GROUP_KEY_CRAFTING = "crafting"
internal const val GROUP_KEY_MAPPING = "mapping"
internal const val GROUP_KEY_ASSIST = "assist"
internal const val GROUP_KEY_DEVELOPER = "developer"
internal const val GROUP_KEY_UNGROUPED = "ungrouped"

internal val MAP_EDITOR_TASK_NAMES = setOf(
    "PetitIslandMapInit",
    "PetitIslandMapUpdate",
)

internal const val BLUEPRINT_TASK_NAME = "PetitPlanetBlueprintBuild"
internal const val WOODCUTTING_TASK_NAME = "PetitAutoWoodcutting"
internal const val FLOWER_PICKING_TASK_NAME = "PetitAutoFlowerPicking"

internal val WHITE_LINE_GATHERING_TASK_NAMES = setOf(
    WOODCUTTING_TASK_NAME,
    FLOWER_PICKING_TASK_NAME,
)

internal fun resolveExecutionModeBadge(runMode: RunMode, backend: RemoteBackend): TaskExecutionModeBadge = when {
    backend == RemoteBackend.ACCESSIBILITY -> TaskExecutionModeBadge.ACCESSIBILITY_FALLBACK
    runMode == RunMode.FOREGROUND -> TaskExecutionModeBadge.FOREGROUND
    else -> TaskExecutionModeBadge.VIRTUAL_DISPLAY
}

internal fun formatExactDurationMs(millis: Long): String {
    val safe = millis.coerceAtLeast(0L)
    if (safe < 1_000L) return "${safe}ms"
    if (safe < 60_000L) return String.format(Locale.ROOT, "%.1fs", safe / 1000.0)
    val totalSec = safe / 1000L
    val hours = totalSec / 3600L
    val minutes = (totalSec % 3600L) / 60L
    val seconds = totalSec % 60L
    return if (hours > 0L) {
        String.format(Locale.ROOT, "%dh %02dm %02ds", hours, minutes, seconds)
    } else {
        String.format(Locale.ROOT, "%dm %02ds", minutes, seconds)
    }
}

internal fun resolveTaskGroupLookup(
    catalog: List<TaskCatalogGroup>,
    tasks: List<ResolvedConfiguredTask>,
    defaultLabels: Map<String, String>,
    toneForGroup: (key: String, fallbackIdx: Int) -> MaaTone,
): Map<String, TaskGroupMeta> {
    val groupByKey = LinkedHashMap<String, TaskGroupMeta>()
    val taskToGroupKey = HashMap<String, String>()

    catalog.forEachIndexed { idx, grp ->
        val key = if (grp.isUngrouped) GROUP_KEY_UNGROUPED else grp.groupName
        val label = if (grp.isUngrouped) {
            defaultLabels[GROUP_KEY_UNGROUPED] ?: GROUP_KEY_UNGROUPED
        } else {
            grp.label.takeIf(String::isNotBlank) ?: defaultLabels[key] ?: key
        }
        groupByKey.putIfAbsent(
            key,
            TaskGroupMeta(
                key = key,
                label = label,
                tone = toneForGroup(key, idx),
                isUngrouped = grp.isUngrouped,
            ),
        )
        grp.tasks.forEach { item ->
            val current = taskToGroupKey[item.taskName]
            if (current == null || current == GROUP_KEY_UNGROUPED) {
                taskToGroupKey[item.taskName] = key
            }
        }
    }

    val metaByTaskName = HashMap<String, TaskGroupMeta>()
    tasks.forEach { task ->
        val mapped = taskToGroupKey[task.taskName]
        val key = when {
            mapped != null && mapped != GROUP_KEY_UNGROUPED -> mapped
            task.taskName in WHITE_LINE_GATHERING_TASK_NAMES -> GROUP_KEY_GATHERING
            task.taskName in MAP_EDITOR_TASK_NAMES || task.taskName == BLUEPRINT_TASK_NAME -> GROUP_KEY_MAPPING
            else -> mapped ?: GROUP_KEY_UNGROUPED
        }
        val meta = groupByKey.getOrPut(key) {
            TaskGroupMeta(
                key = key,
                label = defaultLabels[key] ?: key,
                tone = toneForGroup(key, groupByKey.size),
                isUngrouped = key == GROUP_KEY_UNGROUPED,
            )
        }
        metaByTaskName[task.taskName] = meta
    }

    return metaByTaskName
}

@Composable
internal fun buildTaskGroupLookup(
    catalog: List<TaskCatalogGroup>,
    tasks: List<ResolvedConfiguredTask>,
): Map<String, TaskGroupMeta> {
    val palette = MaaTheme.palette
    val accents = palette.accents

    val defaultLabels = mapOf(
        GROUP_KEY_GAME_CONTROL to stringResource(R.string.tasks_category_game_control),
        GROUP_KEY_ROUTINE to stringResource(R.string.tasks_category_routine),
        GROUP_KEY_PERIODIC to stringResource(R.string.tasks_category_periodic),
        GROUP_KEY_GATHERING to stringResource(R.string.tasks_category_gathering),
        GROUP_KEY_CRAFTING to stringResource(R.string.tasks_category_crafting),
        GROUP_KEY_MAPPING to stringResource(R.string.tasks_category_mapping),
        GROUP_KEY_ASSIST to stringResource(R.string.tasks_category_assist),
        GROUP_KEY_DEVELOPER to stringResource(R.string.tasks_category_developer),
        GROUP_KEY_UNGROUPED to stringResource(R.string.tasks_ungrouped),
    )

    return resolveTaskGroupLookup(
        catalog = catalog,
        tasks = tasks,
        defaultLabels = defaultLabels,
        toneForGroup = { key, fallbackIdx ->
            when (key) {
                GROUP_KEY_GAME_CONTROL -> palette.info
                GROUP_KEY_ROUTINE -> palette.success
                GROUP_KEY_PERIODIC -> palette.violet
                GROUP_KEY_GATHERING -> palette.success
                GROUP_KEY_CRAFTING -> palette.warning
                GROUP_KEY_MAPPING -> palette.warning
                GROUP_KEY_ASSIST -> palette.info
                GROUP_KEY_DEVELOPER -> palette.neutral
                GROUP_KEY_UNGROUPED -> palette.neutral
                else -> accents[fallbackIdx % accents.size]
            }
        },
    )
}

/** Merges persisted [RunDiagnosticReport] task outcomes with the current live [RunLogSnapshot]. */
internal fun deriveTaskLastRunMap(
    tasks: List<ResolvedConfiguredTask>,
    runLog: RunLogSnapshot,
    running: Boolean,
    latestReport: RunDiagnosticReport?,
    activeTaskName: String?,
): Map<String, TaskLastRunInfo> {
    val result = HashMap<String, TaskLastRunInfo>()
    latestReport?.tasks?.forEach { diag ->
        val status = when (diag.status) {
            RunTaskDiagnostic.STATUS_OK -> RunLogTaskStatus.Succeeded
            RunTaskDiagnostic.STATUS_FAILED -> RunLogTaskStatus.Failed
            RunTaskDiagnostic.STATUS_RUNNING -> RunLogTaskStatus.Running
            else -> RunLogTaskStatus.Interrupted
        }
        result[diag.taskId] = TaskLastRunInfo(
            status = status,
            durationMs = diag.durationMs,
            errorCode = diag.errorCode,
            errorMessage = diag.errorMessage,
        )
        if (diag.label.isNotBlank()) {
            result[diag.label] = result.getValue(diag.taskId)
        }
    }

    val groups = groupRunLog(runLog.progress)
    groups.forEachIndexed { idx, group ->
        val title = group.title ?: return@forEachIndexed
        val isLast = idx == groups.lastIndex
        val status = group.status(running = running, isLast = isLast)
        val existing = result[title]
        val updated = TaskLastRunInfo(
            status = status,
            durationMs = group.elapsedMillis ?: existing?.durationMs,
            errorCode = existing?.errorCode,
            errorMessage = existing?.errorMessage,
        )
        result[title] = updated
        tasks.filter { it.label == title || it.taskName == title }.forEach { t ->
            result[t.taskName] = updated
        }
    }

    if (running && !activeTaskName.isNullOrBlank()) {
        result[activeTaskName] = TaskLastRunInfo(status = RunLogTaskStatus.Running)
    }

    return result
}

/** 全量任务列表与拖拽排序 */
@Composable
internal fun TaskList(
    active: ResolvedRunConfiguration,
    locked: Boolean,
    onIntent: (SessionIntent) -> Unit,
    onRequestAddTasks: () -> Unit,
    onEditTask: (String) -> Unit,
    modifier: Modifier = Modifier,
    groupLookup: Map<String, TaskGroupMeta> = emptyMap(),
    taskStatusLookup: Map<String, TaskLastRunInfo> = emptyMap(),
    serverMismatchByInstanceId: Map<String, StartAppServerMismatch> = emptyMap(),
    onInspectTaskError: ((String) -> Unit)? = null,
    experimentalTasksEnabled: Boolean = false,
    acknowledgedExperimentalTasks: Set<String> = emptySet(),
    onAcknowledgeExperimentalTask: (String) -> Unit = {},
) {
    val copySuffix = stringResource(R.string.tasks_copy_suffix)
    val serverMismatchBadge = stringResource(R.string.tasks_start_app_server_mismatch_badge)
    var renamingTask by remember { mutableStateOf<ResolvedConfiguredTask?>(null) }
    var maturityFilter by rememberSaveable(active.id) { mutableStateOf(TaskMaturityFilter.ALL) }
    var pendingExperimentalTask by remember { mutableStateOf<ResolvedConfiguredTask?>(null) }

    if (active.tasks.isEmpty()) {
        MaaEmptyState(
            icon = Icons.Outlined.AddTask,
            title = stringResource(R.string.tasks_empty_task_title),
            hint = stringResource(R.string.tasks_empty_task_hint),
            modifier = modifier,
            action = {
                FilledTonalButton(onClick = onRequestAddTasks, enabled = !locked) {
                    Icon(
                        imageVector = Icons.Outlined.Add,
                        contentDescription = null,
                        modifier = Modifier.size(MaaDesignTokens.IconSize.sm),
                    )
                    Spacer(Modifier.width(MaaDesignTokens.Spacing.xs))
                    Text(stringResource(R.string.tasks_add_task))
                }
            },
        )
        return
    }

    // 拖拽用本地顺序，松手发 MoveTask；DataStore 回流后以权威顺序为准
    val canonicalIds = remember(active.tasks) { active.tasks.map { it.instanceId } }
    val canonicalState = rememberUpdatedState(canonicalIds)
    var pendingOrder by remember(active.id) { mutableStateOf<List<String>?>(null) }

    fun currentOrder(): List<String> {
        val canonical = canonicalState.value
        val pending = pendingOrder
        return if (pending != null && pending.toSet() == canonical.toSet()) pending else canonical
    }

    val listState = rememberLazyListState()
    val reorderableState = rememberReorderableLazyListState(listState) { from, to ->
        pendingOrder = currentOrder().toMutableList().apply {
            add(to.index, removeAt(from.index))
        }
    }
    val tasksById = remember(active.tasks) { active.tasks.associateBy { it.instanceId } }
    val maturityCounts = remember(active.tasks) {
        countTaskMaturities(active.tasks.map { it.maturity })
    }
    val isFiltering = maturityFilter != TaskMaturityFilter.ALL
    val orderedIds = currentOrder()
    val visibleIds = remember(orderedIds, tasksById, maturityFilter) {
        if (maturityFilter == TaskMaturityFilter.ALL) {
            orderedIds
        } else {
            orderedIds.filter { id -> tasksById[id]?.let { maturityFilter.matches(it.maturity) } == true }
        }
    }

    Column(
        modifier = modifier,
        verticalArrangement = Arrangement.spacedBy(MaaDesignTokens.Spacing.sm),
    ) {
        TaskMaturityFilterBar(
            selected = maturityFilter,
            counts = maturityCounts,
            onSelect = { maturityFilter = it },
        )
        if (visibleIds.isEmpty()) {
            MaaEmptyState(
                icon = Icons.Outlined.FilterList,
                title = stringResource(R.string.task_maturity_filter_empty_title),
                hint = stringResource(R.string.task_maturity_filter_empty_hint),
                modifier = Modifier
                    .fillMaxWidth()
                    .weight(1f),
                action = {
                    FilledTonalButton(onClick = { maturityFilter = TaskMaturityFilter.ALL }) {
                        Text(stringResource(R.string.task_maturity_filter_reset))
                    }
                },
            )
        } else {
            LazyColumn(
                state = listState,
                modifier = Modifier
                    .fillMaxWidth()
                    .weight(1f),
                verticalArrangement = Arrangement.spacedBy(MaaDesignTokens.Spacing.sm),
                contentPadding = PaddingValues(bottom = MaaDesignTokens.Spacing.sm),
            ) {
                items(
                    items = visibleIds,
                    key = { it },
                    contentType = { "task" },
                ) { instanceId ->
                    val task = tasksById[instanceId] ?: return@items
                    val lastRun = taskStatusLookup[task.taskName] ?: taskStatusLookup[task.label]
                    ReorderableItem(reorderableState, key = instanceId) { isDragging ->
                        TaskRow(
                            task = task,
                            locked = locked,
                            isDragging = isDragging,
                            showDragHandle = !isFiltering,
                            groupMeta = groupLookup[task.taskName],
                            lastRunInfo = lastRun,
                            serverMismatchWarning = if (serverMismatchByInstanceId.containsKey(instanceId)) {
                                serverMismatchBadge
                            } else {
                                null
                            },
                            onInspectError = if (lastRun?.status == RunLogTaskStatus.Failed && onInspectTaskError != null) {
                                { onInspectTaskError(task.taskName) }
                            } else {
                                null
                            },
                            dragHandleModifier = Modifier.draggableHandle(
                                enabled = !locked && !isFiltering,
                                onDragStopped = {
                                    val target = currentOrder().indexOf(instanceId)
                                    val origin = canonicalState.value.indexOf(instanceId)
                                    if (target >= 0 && origin >= 0 && target != origin) {
                                        onIntent(SessionIntent.MoveTask(active.id, instanceId, target))
                                    }
                                },
                            ),
                            onToggle = { enabled ->
                                if (requiresExperimentalGuardrail(
                                        maturity = task.maturity,
                                        enabling = enabled,
                                        experimentalTasksEnabled = experimentalTasksEnabled,
                                        acknowledgedInSession = task.taskName in acknowledgedExperimentalTasks,
                                    )
                                ) {
                                    pendingExperimentalTask = task
                                } else {
                                    onIntent(SessionIntent.ToggleTask(active.id, task.instanceId, enabled))
                                }
                            },
                            onRemove = {
                                onIntent(SessionIntent.RemoveTask(active.id, task.instanceId))
                            },
                            onDuplicate = {
                                val copyName = uniqueCopyLabel(task.label, copySuffix, active.tasks.map { it.label })
                                onIntent(SessionIntent.DuplicateTask(active.id, task.instanceId, copyName))
                            },
                            onRename = { renamingTask = task },
                            onClick = { onEditTask(task.instanceId) },
                            modifier = Modifier.animateItem(),
                        )
                    }
                }
            }
        }
    }

    pendingExperimentalTask?.let { task ->
        ExperimentalTaskConfirmDialog(
            taskLabel = task.label,
            onAllowOnce = {
                onAcknowledgeExperimentalTask(task.taskName)
                onIntent(SessionIntent.ToggleTask(active.id, task.instanceId, true))
                pendingExperimentalTask = null
            },
            onEnableGlobalAndAllow = {
                onIntent(SessionIntent.SetExperimentalTasksEnabled(true))
                onAcknowledgeExperimentalTask(task.taskName)
                onIntent(SessionIntent.ToggleTask(active.id, task.instanceId, true))
                pendingExperimentalTask = null
            },
            onDismiss = { pendingExperimentalTask = null },
        )
    }

    renamingTask?.let { task ->
        var name by remember(task.instanceId) {
            mutableStateOf(TextFieldValue(task.label, TextRange(0, task.label.length)))
        }
        OpaqueTheme {
            AlertDialog(
                onDismissRequest = { renamingTask = null },
                title = { Text(stringResource(R.string.tasks_rename_dialog_title)) },
                text = {
                    OutlinedTextField(
                        value = name,
                        onValueChange = { name = it },
                        singleLine = true,
                        label = { Text(stringResource(R.string.tasks_rename_label)) },
                    )
                },
                confirmButton = {
                    TextButton(onClick = {
                        onIntent(SessionIntent.RenameTask(active.id, task.instanceId, name.text.trim()))
                        renamingTask = null
                    }) { Text(stringResource(R.string.common_save)) }
                },
                dismissButton = {
                    TextButton(onClick = { renamingTask = null }) {
                        Text(stringResource(R.string.dialog_cancel))
                    }
                },
            )
        }
    }
}

/**
 * 配置选择 +「添加任务」
 * 间距收紧；添加钮与配置卡同圆角 / 同描边厚度，高度拉齐成一组
 */
@Composable
internal fun ConfigurationSelectorRow(
    active: ResolvedRunConfiguration?,
    locked: Boolean,
    logOpen: Boolean,
    onSelectConfig: () -> Unit,
    onAddTasks: () -> Unit,
    onToggleLog: () -> Unit,
    modifier: Modifier = Modifier,
    showLogToggle: Boolean = true,
) {
    Row(
        modifier = modifier
            .fillMaxWidth()
            .height(ConfigRowHeight),
        horizontalArrangement = Arrangement.spacedBy(MaaDesignTokens.Spacing.sm),
        verticalAlignment = Alignment.CenterVertically,
    ) {
        CompositionLocalProvider(LocalMinimumInteractiveComponentSize provides Dp.Unspecified) {
            ConfigurationSelectorCard(
                active = active,
                locked = locked,
                onClick = onSelectConfig,
                modifier = Modifier
                    .weight(1f)
                    .fillMaxHeight(),
            )
            RowActionButton(
                onClick = onAddTasks,
                enabled = !locked && active != null,
                icon = MaaIcons.Add,
                label = stringResource(R.string.tasks_add_task),
            )
            if (showLogToggle) {
                RowActionButton(
                    onClick = onToggleLog,
                    enabled = true,
                    icon = null,
                    label = stringResource(if (logOpen) R.string.common_close else R.string.tasks_log),
                    active = logOpen,
                )
            }
        }
    }
}

/** 配置行三件套的统一高度：容得下一行 titleMedium，再低就压字了 */
private val ConfigRowHeight = 44.dp

@Composable
private fun RowActionButton(
    onClick: () -> Unit,
    enabled: Boolean,
    icon: ImageVector?,
    label: String,
    modifier: Modifier = Modifier,
    active: Boolean = false,
) {
    val style = MaaTheme.style
    val scheme = MaterialTheme.colorScheme
    val tonalOnly = style.useTonalElevationOnly && !scheme.isPureBlackSurface()
    MaaOutlinedButton(
        onClick = onClick,
        enabled = enabled,
        shape = RoundedCornerShape(style.radii.card),
        contentPadding = PaddingValues(horizontal = MaaDesignTokens.Spacing.md),
        colors = ButtonDefaults.outlinedButtonColors(
            containerColor = when {
                active && tonalOnly -> scheme.primaryContainer
                tonalOnly -> scheme.surfaceContainerLow
                else -> Color.Transparent
            },
            contentColor = if (active && tonalOnly) scheme.onPrimaryContainer else scheme.primary,
            disabledContentColor = scheme.onSurface.copy(alpha = MaaDesignTokens.Alpha.disabledContent),
        ),
        border = if (tonalOnly && !active) {
            null
        } else {
            BorderStroke(
                style.cardBorderWidth.coerceAtLeast(MaaDesignTokens.Separator.thickness),
                if (active) scheme.primary else scheme.outline.copy(alpha = style.cardBorderAlpha.coerceAtLeast(0.75f)),
            )
        },
        modifier = modifier.fillMaxHeight(),
    ) {
        if (icon != null) {
            Icon(
                imageVector = icon,
                contentDescription = null,
                modifier = Modifier.size(MaaDesignTokens.IconSize.sm),
            )
            Box(Modifier.size(MaaDesignTokens.Spacing.xs))
        }
        Text(text = label, maxLines = 1)
    }
}

@Composable
private fun ConfigurationSelectorCard(
    active: ResolvedRunConfiguration?,
    locked: Boolean,
    onClick: () -> Unit,
    modifier: Modifier = Modifier,
) {
    MaaSelectableCard(
        selected = false,
        onClick = onClick,
        enabled = !locked,
        modifier = modifier,
    ) {
        Row(
            modifier = Modifier
                .fillMaxHeight()
                .padding(horizontal = MaaDesignTokens.Spacing.md),
            verticalAlignment = Alignment.CenterVertically,
            horizontalArrangement = Arrangement.spacedBy(MaaDesignTokens.Spacing.sm),
        ) {
            Icon(
                imageVector = Icons.Outlined.Layers,
                contentDescription = null,
                tint = MaterialTheme.colorScheme.onSurfaceVariant,
                modifier = Modifier.size(MaaDesignTokens.IconSize.md),
            )
            Text(
                text = active?.name ?: stringResource(R.string.config_select),
                style = MaterialTheme.typography.titleMedium,
                maxLines = 1,
                overflow = TextOverflow.Ellipsis,
                modifier = Modifier.weight(1f),
            )
            Icon(
                imageVector = Icons.Outlined.UnfoldMore,
                contentDescription = null,
                tint = MaterialTheme.colorScheme.onSurfaceVariant,
                modifier = Modifier.size(MaaDesignTokens.IconSize.md),
            )
        }
    }
}
