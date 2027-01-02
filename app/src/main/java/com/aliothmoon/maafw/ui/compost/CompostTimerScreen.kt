package com.aliothmoon.maafw.ui.compost

import com.aliothmoon.maafw.ui.components.PetitHelpButton
import android.widget.Toast
import androidx.compose.foundation.BorderStroke
import androidx.compose.foundation.layout.Arrangement
import androidx.compose.foundation.layout.Column
import androidx.compose.foundation.layout.ExperimentalLayoutApi
import androidx.compose.foundation.layout.FlowRow
import androidx.compose.foundation.layout.PaddingValues
import androidx.compose.foundation.layout.Row
import androidx.compose.foundation.layout.Spacer
import androidx.compose.foundation.layout.fillMaxSize
import androidx.compose.foundation.layout.fillMaxWidth
import androidx.compose.foundation.layout.height
import androidx.compose.foundation.layout.padding
import androidx.compose.foundation.layout.size
import androidx.compose.foundation.lazy.LazyColumn
import androidx.compose.foundation.lazy.items
import androidx.compose.foundation.rememberScrollState
import androidx.compose.foundation.shape.RoundedCornerShape
import androidx.compose.foundation.text.KeyboardOptions
import androidx.compose.foundation.verticalScroll
import androidx.compose.material.icons.Icons
import androidx.compose.material.icons.outlined.Add
import androidx.compose.material.icons.outlined.CheckCircle
import androidx.compose.material.icons.outlined.DeleteOutline
import androidx.compose.material.icons.outlined.Eco
import androidx.compose.material.icons.outlined.NotificationsActive
import androidx.compose.material.icons.outlined.NotificationsOff
import androidx.compose.material.icons.outlined.WarningAmber
import androidx.compose.material3.AlertDialog
import androidx.compose.material3.ExperimentalMaterial3Api
import androidx.compose.material3.FloatingActionButton
import androidx.compose.material3.Icon
import androidx.compose.material3.IconButton
import androidx.compose.material3.LinearProgressIndicator
import androidx.compose.material3.MaterialTheme
import androidx.compose.material3.OutlinedTextField
import androidx.compose.material3.Scaffold
import androidx.compose.material3.Surface
import androidx.compose.material3.Text
import androidx.compose.material3.TextButton
import androidx.compose.material3.TopAppBar
import androidx.compose.material3.TopAppBarDefaults
import androidx.compose.runtime.Composable
import androidx.compose.runtime.LaunchedEffect
import androidx.compose.runtime.getValue
import androidx.compose.runtime.mutableIntStateOf
import androidx.compose.runtime.mutableStateOf
import androidx.compose.runtime.remember
import androidx.compose.runtime.saveable.rememberSaveable
import androidx.compose.runtime.setValue
import androidx.compose.ui.Alignment
import androidx.compose.ui.Modifier
import androidx.compose.ui.draw.clip
import androidx.compose.ui.platform.LocalContext
import androidx.compose.ui.res.stringResource
import androidx.compose.ui.text.font.FontWeight
import androidx.compose.ui.text.input.KeyboardType
import androidx.compose.ui.text.style.TextOverflow
import androidx.compose.ui.unit.dp
import androidx.lifecycle.ViewModel
import androidx.lifecycle.ViewModelProvider
import androidx.lifecycle.compose.collectAsStateWithLifecycle
import androidx.lifecycle.viewmodel.compose.viewModel
import com.aliothmoon.maafw.R
import com.aliothmoon.maafw.compost.AndroidCompostReminderNotifier
import com.aliothmoon.maafw.compost.CompostReminderGateway
import com.aliothmoon.maafw.compost.CompostSlotRecord
import com.aliothmoon.maafw.compost.CompostSlotStatus
import com.aliothmoon.maafw.compost.CompostTimerSpec
import com.aliothmoon.maafw.compost.CompostTimerStore
import com.aliothmoon.maafw.constant.AppPaths
import com.aliothmoon.maafw.theme.MaaDesignTokens
import com.aliothmoon.maafw.theme.MaaIcons
import com.aliothmoon.maafw.theme.MaaTheme
import com.aliothmoon.maafw.theme.OpaqueTheme
import com.aliothmoon.maafw.ui.components.MaaButton
import com.aliothmoon.maafw.ui.components.MaaCard
import com.aliothmoon.maafw.ui.components.MaaChoiceChip
import com.aliothmoon.maafw.ui.components.MaaEmptyState
import com.aliothmoon.maafw.ui.components.MaaOutlinedButton
import com.aliothmoon.maafw.ui.components.MaaSwitchRow
import com.aliothmoon.maafw.ui.components.MaaToneBadge
import java.io.File
import java.time.Instant
import java.time.ZoneId
import java.time.format.DateTimeFormatter
import java.util.Locale
import kotlinx.coroutines.Dispatchers
import kotlinx.coroutines.withContext

/** 配肥箱倒计时独立路由常量（解耦主壳导航，便于协调者无冲突挂接）。 */
object CompostTimerRoutes {
    const val COMPOST_TIMER = "compost_timer"
}

private enum class CompostPageTab {
    TIMERS,
    PLANNER,
}

private val DUE_TIME_FORMATTER: DateTimeFormatter = DateTimeFormatter.ofPattern("MM-dd HH:mm")

/**
 * 配肥箱多槽位倒计时独立 Compose 页面（语义对齐上游 #1545）：
 * - 零侵入主壳导航，可直接通过 `CompostTimerRoutes.COMPOST_TIMER` 挂载；
 * - 未传入外部 [store] 时默认落盘至 `<AppPaths.ROOT>/compost_timers/compost_timers.json`（走 `AtomicFileStore`）。
 */
@OptIn(ExperimentalMaterial3Api::class)
@Composable
fun CompostTimerScreen(
    onBack: () -> Unit,
    modifier: Modifier = Modifier,
    store: CompostTimerStore? = null,
    notifier: CompostReminderGateway? = null,
) {
    val context = LocalContext.current
    val resolvedStore = remember(store, context) {
        store ?: run {
            val baseDir = AppPaths.storageLayoutOrNull()?.externalRoot
                ?: context.getExternalFilesDir(null)
                ?: context.filesDir
            CompostTimerStore(
                storageDir = File(baseDir, CompostTimerStore.DIR_NAME),
                deferInitialLoad = true,
            )
        }
    }
    val resolvedNotifier = remember(notifier, context) {
        notifier ?: AndroidCompostReminderNotifier(context)
    }
    val vm: CompostTimerViewModel = viewModel(
        factory = remember(resolvedStore, resolvedNotifier) {
            object : ViewModelProvider.Factory {
                @Suppress("UNCHECKED_CAST")
                override fun <T : ViewModel> create(modelClass: Class<T>): T =
                    CompostTimerViewModel(
                        store = resolvedStore,
                        notifier = resolvedNotifier,
                    ) as T
            }
        },
    )
    LaunchedEffect(resolvedStore, vm) {
        if (!resolvedStore.isLoaded) {
            withContext(Dispatchers.IO) {
                resolvedStore.ensureLoaded()
            }
            vm.checkDueSlots()
        }
    }
    val uiState by vm.uiState.collectAsStateWithLifecycle()

    var selectedTab by rememberSaveable { mutableStateOf(CompostPageTab.TIMERS) }
    var showCreateDialog by rememberSaveable { mutableStateOf(false) }
    var pendingCancelSlot by remember { mutableStateOf<CompostSlotRecord?>(null) }
    var showUnblockDialog by remember { mutableStateOf(false) }

    Scaffold(
        modifier = modifier.fillMaxSize(),
        containerColor = MaterialTheme.colorScheme.background,
        topBar = {
            TopAppBar(
                colors = TopAppBarDefaults.topAppBarColors(
                    containerColor = MaterialTheme.colorScheme.background,
                    titleContentColor = MaterialTheme.colorScheme.onBackground,
                ),
                title = {
                    Text(
                        text = stringResource(R.string.compost_screen_title),
                        maxLines = 1,
                        overflow = TextOverflow.Ellipsis,
                    )
                },
                navigationIcon = {
                    IconButton(onClick = onBack) {
                        Icon(
                            imageVector = MaaIcons.ArrowBack,
                            contentDescription = stringResource(R.string.common_back),
                        )
                    }
                },
                actions = {
                    IconButton(onClick = { vm.refreshNow() }) {
                        Icon(
                            imageVector = MaaIcons.Refresh,
                            contentDescription = stringResource(R.string.compost_action_refresh),
                        )
                    }
                    PetitHelpButton(workbenchId = "compost")
                },
            )
        },
        floatingActionButton = {
            if (selectedTab == CompostPageTab.TIMERS) {
                FloatingActionButton(
                    onClick = { showCreateDialog = true },
                    containerColor = MaterialTheme.colorScheme.primary,
                    contentColor = MaterialTheme.colorScheme.onPrimary,
                ) {
                    Icon(
                        imageVector = Icons.Outlined.Add,
                        contentDescription = stringResource(R.string.compost_action_add_batch),
                    )
                }
            }
        },
    ) { padding ->
        val pagePad = MaaTheme.style.layout.pageHorizontalPadding
        LazyColumn(
            modifier = Modifier
                .fillMaxSize()
                .padding(padding),
            contentPadding = PaddingValues(
                start = pagePad,
                end = pagePad,
                top = MaaDesignTokens.Spacing.sm,
                bottom = 88.dp,
            ),
            verticalArrangement = Arrangement.spacedBy(MaaDesignTokens.Spacing.md),
        ) {
            item(key = "view_tabs") {
                Row(
                    modifier = Modifier.fillMaxWidth(),
                    horizontalArrangement = Arrangement.spacedBy(MaaDesignTokens.Spacing.xs),
                ) {
                    MaaChoiceChip(
                        label = stringResource(R.string.compost_tab_timers),
                        selected = selectedTab == CompostPageTab.TIMERS,
                        onClick = { selectedTab = CompostPageTab.TIMERS },
                    )
                    MaaChoiceChip(
                        label = stringResource(R.string.compost_tab_planner),
                        selected = selectedTab == CompostPageTab.PLANNER,
                        onClick = { selectedTab = CompostPageTab.PLANNER },
                    )
                }
            }

            if (selectedTab == CompostPageTab.PLANNER) {
                item(key = "planner_host") {
                    FertilizerPlannerHost(
                        nowMs = uiState.nowMs,
                        onStartTimer = { bags, label ->
                            val slotIndex = uiState.recommendedSlotIndex()
                            if (vm.startBatch(slotIndex = slotIndex, bags = bags, label = label)) {
                                Toast.makeText(
                                    context,
                                    context.getString(R.string.compost_toast_timer_started_fmt, slotIndex, bags),
                                    Toast.LENGTH_SHORT,
                                ).show()
                                selectedTab = CompostPageTab.TIMERS
                            } else {
                                Toast.makeText(context, R.string.compost_toast_save_failed, Toast.LENGTH_SHORT).show()
                            }
                        },
                    )
                }
            } else {
                if (uiState.isPersistBlocked || uiState.storageError != null) {
                    item(key = "storage_warning") {
                        CompostStorageErrorCard(
                            isBlocked = uiState.isPersistBlocked,
                            onRequestReset = { showUnblockDialog = true },
                        )
                    }
                }

                item(key = "overview") {
                    CompostOverviewCard(
                        runningCount = uiState.runningCount,
                        readyCount = uiState.readyCount,
                        reminderMuted = uiState.reminderMuted,
                        onToggleMuted = { muted ->
                            if (!vm.setReminderMuted(muted)) {
                                Toast.makeText(context, R.string.compost_toast_save_failed, Toast.LENGTH_SHORT).show()
                            }
                        },
                        onClearAllReady = {
                            val removed = vm.clearAllReady()
                            if (removed > 0) {
                                Toast.makeText(
                                    context,
                                    context.getString(R.string.compost_toast_cleared_ready_fmt, removed),
                                    Toast.LENGTH_SHORT,
                                ).show()
                            }
                        },
                    )
                }

                if (uiState.activeSlots.isEmpty()) {
                    item(key = "empty") {
                        MaaCard {
                            MaaEmptyState(
                                icon = Icons.Outlined.Eco,
                                title = stringResource(R.string.compost_empty_title),
                                hint = stringResource(R.string.compost_empty_hint),
                                modifier = Modifier.padding(vertical = MaaDesignTokens.Spacing.lg),
                                action = {
                                    MaaButton(onClick = { showCreateDialog = true }) {
                                        Text(text = stringResource(R.string.compost_action_add_batch))
                                    }
                                },
                            )
                        }
                    }
                } else {
                    items(uiState.activeSlots, key = { it.id }) { slot ->
                        CompostSlotCard(
                            slot = slot,
                            nowMs = uiState.nowMs,
                            globalMuted = uiState.reminderMuted,
                            onToggleReminder = { enabled ->
                                if (!vm.setSlotReminderEnabled(slot.id, enabled)) {
                                    Toast.makeText(context, R.string.compost_toast_save_failed, Toast.LENGTH_SHORT).show()
                                }
                            },
                            onPrimaryAction = {
                                if (slot.statusAt(uiState.nowMs) == CompostSlotStatus.READY) {
                                    vm.clearSlot(slot.id)
                                } else {
                                    pendingCancelSlot = slot
                                }
                            },
                        )
                    }
                }
            }
        }
    }

    if (showCreateDialog) {
        CompostStartBatchDialog(
            initialSlotIndex = uiState.recommendedSlotIndex(),
            occupiedSlotIndices = uiState.activeSlots.mapTo(HashSet()) { it.slotIndex },
            onDismiss = { showCreateDialog = false },
            onConfirm = { slotIndex, bags, label, customMinutes ->
                val ok = vm.startBatch(
                    slotIndex = slotIndex,
                    bags = bags,
                    label = label,
                    customDurationMinutes = customMinutes,
                )
                if (ok) {
                    showCreateDialog = false
                } else {
                    Toast.makeText(context, R.string.compost_toast_save_failed, Toast.LENGTH_SHORT).show()
                }
            },
        )
    }

    pendingCancelSlot?.let { target ->
        OpaqueTheme {
            AlertDialog(
                onDismissRequest = { pendingCancelSlot = null },
                title = { Text(text = stringResource(R.string.compost_cancel_confirm_title)) },
                text = {
                    val slotName = target.label.ifBlank {
                        stringResource(R.string.compost_slot_default_name_fmt, target.slotIndex)
                    }
                    Text(text = stringResource(R.string.compost_cancel_confirm_body_fmt, slotName, target.bags))
                },
                confirmButton = {
                    TextButton(
                        onClick = {
                            vm.clearSlot(target.id)
                            pendingCancelSlot = null
                        },
                    ) {
                        Text(
                            text = stringResource(R.string.compost_action_cancel_slot),
                            color = MaterialTheme.colorScheme.error,
                        )
                    }
                },
                dismissButton = {
                    TextButton(onClick = { pendingCancelSlot = null }) {
                        Text(text = stringResource(R.string.compost_action_keep_slot))
                    }
                },
            )
        }
    }

    if (showUnblockDialog) {
        OpaqueTheme {
            AlertDialog(
                onDismissRequest = { showUnblockDialog = false },
                title = { Text(text = stringResource(R.string.compost_storage_reset_title)) },
                text = { Text(text = stringResource(R.string.compost_storage_reset_body)) },
                confirmButton = {
                    TextButton(
                        onClick = {
                            vm.clearAndUnblockStorage()
                            showUnblockDialog = false
                        },
                    ) {
                        Text(
                            text = stringResource(R.string.compost_storage_reset_confirm),
                            color = MaterialTheme.colorScheme.error,
                        )
                    }
                },
                dismissButton = {
                    TextButton(onClick = { showUnblockDialog = false }) {
                        Text(text = stringResource(R.string.dialog_cancel))
                    }
                },
            )
        }
    }
}

@Composable
private fun CompostStorageErrorCard(
    isBlocked: Boolean,
    onRequestReset: () -> Unit,
) {
    val palette = MaaTheme.palette
    Surface(
        modifier = Modifier.fillMaxWidth(),
        shape = RoundedCornerShape(MaaTheme.style.radii.card),
        color = palette.warning.container.copy(alpha = 0.72f),
        border = BorderStroke(1.dp, palette.warning.content.copy(alpha = 0.5f)),
    ) {
        Column(
            modifier = Modifier.padding(MaaDesignTokens.Spacing.md),
            verticalArrangement = Arrangement.spacedBy(MaaDesignTokens.Spacing.xs),
        ) {
            Row(
                verticalAlignment = Alignment.CenterVertically,
                horizontalArrangement = Arrangement.spacedBy(MaaDesignTokens.Spacing.xs),
            ) {
                Icon(
                    imageVector = Icons.Outlined.WarningAmber,
                    contentDescription = null,
                    tint = palette.warning.content,
                    modifier = Modifier.size(18.dp),
                )
                Text(
                    text = stringResource(
                        if (isBlocked) R.string.compost_storage_blocked_title
                        else R.string.compost_storage_recovered_title,
                    ),
                    style = MaterialTheme.typography.titleSmall,
                    fontWeight = FontWeight.SemiBold,
                    color = palette.warning.content,
                )
            }
            Text(
                text = stringResource(
                    if (isBlocked) R.string.compost_storage_blocked_hint
                    else R.string.compost_storage_recovered_hint,
                ),
                style = MaterialTheme.typography.bodySmall,
                color = MaterialTheme.colorScheme.onSurface,
            )
            if (isBlocked) {
                MaaOutlinedButton(onClick = onRequestReset) {
                    Text(text = stringResource(R.string.compost_storage_reset_confirm))
                }
            }
        }
    }
}

@Composable
private fun CompostOverviewCard(
    runningCount: Int,
    readyCount: Int,
    reminderMuted: Boolean,
    onToggleMuted: (Boolean) -> Unit,
    onClearAllReady: () -> Unit,
) {
    val palette = MaaTheme.palette
    MaaCard(title = stringResource(R.string.compost_overview_title)) {
        Row(
            modifier = Modifier.fillMaxWidth(),
            horizontalArrangement = Arrangement.SpaceEvenly,
        ) {
            CompostMetricTile(
                label = stringResource(R.string.compost_metric_running),
                value = runningCount.toString(),
            )
            CompostMetricTile(
                label = stringResource(R.string.compost_metric_ready),
                value = readyCount.toString(),
            )
            CompostMetricTile(
                label = stringResource(R.string.compost_metric_capacity),
                value = "${runningCount + readyCount}/${CompostTimerSpec.MAX_SLOT_INDEX}",
            )
        }
        MaaSwitchRow(
            label = stringResource(R.string.compost_reminder_switch_label),
            checked = !reminderMuted,
            onCheckedChange = { enabled -> onToggleMuted(!enabled) },
        )
        if (readyCount > 0) {
            Row(
                modifier = Modifier.fillMaxWidth(),
                horizontalArrangement = Arrangement.SpaceBetween,
                verticalAlignment = Alignment.CenterVertically,
            ) {
                MaaToneBadge(
                    text = stringResource(R.string.compost_ready_banner_fmt, readyCount),
                    tone = palette.success,
                )
                TextButton(onClick = onClearAllReady) {
                    Text(text = stringResource(R.string.compost_action_clear_all_ready))
                }
            }
        }
    }
}

@Composable
private fun CompostMetricTile(label: String, value: String) {
    Column(horizontalAlignment = Alignment.CenterHorizontally) {
        Text(
            text = value,
            style = MaterialTheme.typography.headlineSmall.copy(fontFeatureSettings = "tnum"),
            fontWeight = FontWeight.Bold,
            color = MaterialTheme.colorScheme.onSurface,
        )
        Text(
            text = label,
            style = MaterialTheme.typography.labelSmall,
            color = MaterialTheme.colorScheme.onSurfaceVariant,
        )
    }
}

@Composable
private fun CompostSlotCard(
    slot: CompostSlotRecord,
    nowMs: Long,
    globalMuted: Boolean,
    onToggleReminder: (Boolean) -> Unit,
    onPrimaryAction: () -> Unit,
) {
    val scheme = MaterialTheme.colorScheme
    val palette = MaaTheme.palette
    val status = slot.statusAt(nowMs)
    val isReady = status == CompostSlotStatus.READY
    val slotTitle = slot.label.ifBlank {
        stringResource(R.string.compost_slot_default_name_fmt, slot.slotIndex)
    }
    val remainingSecs = slot.remainingSeconds(nowMs)
    val progress = slot.progressFraction(nowMs)
    val progressPct = slot.progressPercent(nowMs)
    val dueText = remember(slot.dueAtMs) {
        runCatching {
            Instant.ofEpochMilli(slot.dueAtMs).atZone(ZoneId.systemDefault()).format(DUE_TIME_FORMATTER)
        }.getOrDefault("--:--")
    }
    val durationHours = slot.durationMinutes / 60
    val durationMins = slot.durationMinutes % 60

    MaaCard(
        title = slotTitle,
        trailing = {
            Row(
                verticalAlignment = Alignment.CenterVertically,
                horizontalArrangement = Arrangement.spacedBy(MaaDesignTokens.Spacing.xs),
            ) {
                MaaToneBadge(
                    text = stringResource(
                        if (isReady) R.string.compost_status_ready else R.string.compost_status_running,
                    ),
                    tone = if (isReady) palette.success else palette.info,
                )
                IconButton(
                    onClick = { onToggleReminder(!slot.reminderEnabled) },
                    enabled = !globalMuted,
                ) {
                    Icon(
                        imageVector = if (slot.reminderEnabled && !globalMuted) {
                            Icons.Outlined.NotificationsActive
                        } else {
                            Icons.Outlined.NotificationsOff
                        },
                        contentDescription = stringResource(R.string.compost_reminder_switch_label),
                        tint = if (slot.reminderEnabled && !globalMuted) {
                            scheme.primary
                        } else {
                            scheme.onSurfaceVariant
                        },
                        modifier = Modifier.size(18.dp),
                    )
                }
            }
        },
    ) {
        Row(
            modifier = Modifier.fillMaxWidth(),
            horizontalArrangement = Arrangement.SpaceBetween,
            verticalAlignment = Alignment.Bottom,
        ) {
            Column(verticalArrangement = Arrangement.spacedBy(2.dp)) {
                Text(
                    text = stringResource(
                        if (isReady) R.string.compost_label_ready_to_collect
                        else R.string.compost_label_remaining,
                    ),
                    style = MaterialTheme.typography.labelSmall,
                    color = scheme.onSurfaceVariant,
                )
                Text(
                    text = if (isReady) {
                        stringResource(R.string.compost_status_ready)
                    } else {
                        formatCountdown(remainingSecs)
                    },
                    style = MaterialTheme.typography.headlineMedium.copy(fontFeatureSettings = "tnum"),
                    fontWeight = FontWeight.Bold,
                    color = if (isReady) palette.success.content else scheme.primary,
                )
            }
            Column(horizontalAlignment = Alignment.End) {
                Text(
                    text = stringResource(R.string.compost_label_due_at_fmt, dueText),
                    style = MaterialTheme.typography.bodySmall.copy(fontFeatureSettings = "tnum"),
                    fontWeight = FontWeight.Medium,
                    color = scheme.onSurface,
                )
                Text(
                    text = stringResource(
                        R.string.compost_batch_meta_fmt,
                        slot.bags,
                        durationHours,
                        durationMins,
                    ),
                    style = MaterialTheme.typography.labelSmall,
                    color = scheme.onSurfaceVariant,
                )
            }
        }

        if (!isReady) {
            Row(
                modifier = Modifier.fillMaxWidth(),
                verticalAlignment = Alignment.CenterVertically,
                horizontalArrangement = Arrangement.spacedBy(MaaDesignTokens.Spacing.sm),
            ) {
                LinearProgressIndicator(
                    progress = { progress },
                    modifier = Modifier
                        .weight(1f)
                        .height(6.dp)
                        .clip(RoundedCornerShape(3.dp)),
                )
                Text(
                    text = "$progressPct%",
                    style = MaterialTheme.typography.labelSmall.copy(fontFeatureSettings = "tnum"),
                    color = scheme.onSurfaceVariant,
                )
            }
        }

        Row(
            modifier = Modifier.fillMaxWidth(),
            horizontalArrangement = Arrangement.End,
        ) {
            if (isReady) {
                MaaButton(onClick = onPrimaryAction) {
                    Icon(
                        imageVector = Icons.Outlined.CheckCircle,
                        contentDescription = null,
                        modifier = Modifier.size(16.dp),
                    )
                    Spacer(Modifier.size(6.dp))
                    Text(text = stringResource(R.string.compost_action_collect_clear))
                }
            } else {
                MaaOutlinedButton(onClick = onPrimaryAction) {
                    Icon(
                        imageVector = Icons.Outlined.DeleteOutline,
                        contentDescription = null,
                        modifier = Modifier.size(16.dp),
                    )
                    Spacer(Modifier.size(6.dp))
                    Text(text = stringResource(R.string.compost_action_cancel_slot))
                }
            }
        }
    }
}

@OptIn(ExperimentalLayoutApi::class)
@Composable
private fun CompostStartBatchDialog(
    initialSlotIndex: Int,
    occupiedSlotIndices: Set<Int>,
    onDismiss: () -> Unit,
    onConfirm: (slotIndex: Int, bags: Int, label: String, customMinutes: Int?) -> Unit,
) {
    var selectedSlot by remember { mutableIntStateOf(initialSlotIndex) }
    var selectedBags by remember { mutableIntStateOf(50) }
    var labelDraft by remember { mutableStateOf("") }
    var useCustomMinutes by remember { mutableStateOf(false) }
    var customMinutesDraft by remember { mutableStateOf("") }

    val standardMinutes = remember(selectedBags) { CompostTimerSpec.expectedDurationMinutes(selectedBags) }
    val parsedCustom = customMinutesDraft.trim().toIntOrNull()
    val effectiveCustom = if (useCustomMinutes) parsedCustom else null
    val validCustom = !useCustomMinutes || (
        effectiveCustom != null &&
            effectiveCustom in CompostTimerSpec.MIN_CUSTOM_MINUTES..CompostTimerSpec.MAX_CUSTOM_MINUTES
        )

    OpaqueTheme {
        AlertDialog(
            onDismissRequest = onDismiss,
            title = { Text(text = stringResource(R.string.compost_dialog_start_title)) },
            text = {
                Column(
                    modifier = Modifier
                        .fillMaxWidth()
                        .verticalScroll(rememberScrollState()),
                    verticalArrangement = Arrangement.spacedBy(MaaDesignTokens.Spacing.sm),
                ) {
                    Text(
                        text = stringResource(R.string.compost_dialog_slot_label),
                        style = MaterialTheme.typography.labelMedium,
                        fontWeight = FontWeight.SemiBold,
                    )
                    FlowRow(
                        horizontalArrangement = Arrangement.spacedBy(6.dp),
                        verticalArrangement = Arrangement.spacedBy(6.dp),
                    ) {
                        for (idx in CompostTimerSpec.MIN_SLOT_INDEX..CompostTimerSpec.MAX_SLOT_INDEX) {
                            val busyMark = if (idx in occupiedSlotIndices) "*" else ""
                            MaaChoiceChip(
                                label = "#$idx$busyMark",
                                selected = selectedSlot == idx,
                                onClick = { selectedSlot = idx },
                            )
                        }
                    }

                    Text(
                        text = stringResource(R.string.compost_dialog_bags_label),
                        style = MaterialTheme.typography.labelMedium,
                        fontWeight = FontWeight.SemiBold,
                    )
                    FlowRow(
                        horizontalArrangement = Arrangement.spacedBy(6.dp),
                        verticalArrangement = Arrangement.spacedBy(6.dp),
                    ) {
                        CompostTimerSpec.OFFICIAL_BAG_TIERS.forEach { bags ->
                            MaaChoiceChip(
                                label = stringResource(R.string.compost_bags_chip_fmt, bags),
                                selected = selectedBags == bags,
                                onClick = { selectedBags = bags },
                            )
                        }
                    }

                    Text(
                        text = stringResource(
                            R.string.compost_dialog_standard_duration_fmt,
                            standardMinutes / 60,
                            standardMinutes % 60,
                        ),
                        style = MaterialTheme.typography.bodySmall,
                        color = MaterialTheme.colorScheme.onSurfaceVariant,
                    )

                    MaaSwitchRow(
                        label = stringResource(R.string.compost_dialog_custom_duration_switch),
                        checked = useCustomMinutes,
                        onCheckedChange = { enabled ->
                            useCustomMinutes = enabled
                            if (enabled && customMinutesDraft.isBlank()) {
                                customMinutesDraft = standardMinutes.toString()
                            }
                        },
                    )

                    if (useCustomMinutes) {
                        OutlinedTextField(
                            value = customMinutesDraft,
                            onValueChange = { input ->
                                customMinutesDraft = input.filter { it.isDigit() }.take(4)
                            },
                            label = { Text(text = stringResource(R.string.compost_dialog_custom_minutes_label)) },
                            singleLine = true,
                            isError = !validCustom,
                            keyboardOptions = KeyboardOptions(keyboardType = KeyboardType.Number),
                            modifier = Modifier.fillMaxWidth(),
                        )
                    }

                    OutlinedTextField(
                        value = labelDraft,
                        onValueChange = { labelDraft = it.take(CompostTimerSpec.MAX_LABEL_LENGTH) },
                        label = { Text(text = stringResource(R.string.compost_dialog_note_label)) },
                        singleLine = true,
                        modifier = Modifier.fillMaxWidth(),
                    )
                }
            },
            confirmButton = {
                TextButton(
                    enabled = validCustom,
                    onClick = { onConfirm(selectedSlot, selectedBags, labelDraft, effectiveCustom) },
                ) {
                    Text(text = stringResource(R.string.compost_action_start))
                }
            },
            dismissButton = {
                TextButton(onClick = onDismiss) {
                    Text(text = stringResource(R.string.dialog_cancel))
                }
            },
        )
    }
}

internal fun formatCountdown(remainingSeconds: Long): String {
    val safe = remainingSeconds.coerceAtLeast(0L)
    val h = safe / 3600L
    val m = (safe % 3600L) / 60L
    val s = safe % 60L
    return String.format(Locale.US, "%02d:%02d:%02d", h, m, s)
}
