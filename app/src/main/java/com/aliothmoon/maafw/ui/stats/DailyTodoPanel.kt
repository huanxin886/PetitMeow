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
import androidx.compose.foundation.rememberScrollState
import androidx.compose.foundation.shape.RoundedCornerShape
import androidx.compose.foundation.verticalScroll
import androidx.compose.material.icons.Icons
import androidx.compose.material.icons.automirrored.filled.KeyboardArrowRight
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
import androidx.compose.runtime.produceState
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
import androidx.lifecycle.compose.collectAsStateWithLifecycle
import com.aliothmoon.maafw.MaaDispatchers
import com.aliothmoon.maafw.R
import com.aliothmoon.maafw.config.GameServerPackageResolver
import com.aliothmoon.maafw.config.UserConfigurationStore
import com.aliothmoon.maafw.neighbor.NeighborGiftCatalog
import com.aliothmoon.maafw.neighbor.NeighborProfileData
import com.aliothmoon.maafw.stats.AccountScopedStatsBus
import com.aliothmoon.maafw.stats.BUILTIN_CHECKLIST_ITEMS
import com.aliothmoon.maafw.stats.CHECKLIST_MAX_STEPS
import com.aliothmoon.maafw.stats.ChecklistCategory
import com.aliothmoon.maafw.stats.ChecklistResetKind
import com.aliothmoon.maafw.stats.DEFAULT_CHECKLIST_SERVER
import com.aliothmoon.maafw.stats.DailyTodoBus
import com.aliothmoon.maafw.stats.DailyTodoSnapshot
import com.aliothmoon.maafw.stats.NeighborFilter
import com.aliothmoon.maafw.stats.SettledNeighborsSnapshot
import com.aliothmoon.maafw.stats.isChecklistItemComplete
import com.aliothmoon.maafw.stats.isValidChecklistExternalUrl
import com.aliothmoon.maafw.stats.neighborChecklistItemId
import com.aliothmoon.maafw.stats.normalizeChecklistServer
import com.aliothmoon.maafw.stats.resolveChecklistCheckinUrl
import com.aliothmoon.maafw.theme.MaaDesignTokens
import com.aliothmoon.maafw.ui.components.MaaButton
import com.aliothmoon.maafw.ui.components.MaaCard
import com.aliothmoon.maafw.ui.components.MaaOutlinedButton
import com.aliothmoon.maafw.ui.neighbor.NeighborDirectoryRuntime
import java.util.Locale
import kotlinx.coroutines.withContext
import org.koin.core.context.GlobalContext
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
    val jumpTarget: String? = null,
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

/** 根据内置清单 ID 推导二级页面跳转标识（供协调者在主壳导航统一接线）。 */
internal fun resolveChecklistJumpTarget(itemId: String): String? = when (itemId) {
    "buy_star_anchors", "starsea_voyage" -> "starsea"
    "flower_breeding" -> "flower"
    "water_crops_flowers", "check_crop_prices" -> "crop"
    "fertilizer_compost" -> "compost"
    "daily_cooking_proficiency" -> "cooking"
    "craft_furniture_gifts", "glenn_shop" -> "living"
    "galactic_bazaar" -> "bazaar"
    "fishing_session", "bug_catching", "beachcombing_patrol", "claim_omnidex" -> "stats"
    else -> null
}

/** 将应用当前配置的游戏包名映射为每日清单区服分桶键（避免写死 `DEFAULT_CHECKLIST_SERVER`）。 */
internal fun resolveChecklistServerFromPackage(packageName: String?): String = when (packageName?.trim()) {
    GameServerPackageResolver.GLOBAL_GAME_PACKAGE -> "asia"
    GameServerPackageResolver.OFFICIAL_GAME_PACKAGE,
    GameServerPackageResolver.BILIBILI_GAME_PACKAGE,
    -> "cn"
    else -> DEFAULT_CHECKLIST_SERVER
}

/**
 * 统计页「每日清单」Tab 面板（已清理下方重复旧版日常/周常待办区）：
 * 保留与 [FishingStatsScreen] 完全兼容的调用签名，同时替换旧 12 人占位目录为真实 10 人 [NeighborGiftCatalog]，
 * 动态解析当前游戏区服并透传 [onJumpTarget] 快捷跳转回调。
 */
internal fun LazyListScope.dailyTodoSection(
    todoSnapshot: DailyTodoSnapshot,
    @Suppress("UNUSED_PARAMETER") neighborsSnapshot: SettledNeighborsSnapshot,
    neighborFilter: NeighborFilter,
    @Suppress("UNUSED_PARAMETER") draftTitle: String,
    nowMs: Long,
    onNeighborFilterChange: (NeighborFilter) -> Unit,
    @Suppress("UNUSED_PARAMETER") onDraftTitleChange: (String) -> Unit,
    server: String? = null,
    onJumpTarget: ((String) -> Unit)? = null,
) {
    item(key = "daily_checklist_section") {
        DailyChecklistSection(
            todoSnapshot = todoSnapshot,
            nowMs = nowMs,
            server = server,
            neighborFilter = neighborFilter,
            onNeighborFilterChange = onNeighborFilterChange,
            onJumpTarget = onJumpTarget,
            showNeighborQuickSection = true,
        )
    }
}

@OptIn(ExperimentalLayoutApi::class)
@Composable
internal fun DailyChecklistSection(
    todoSnapshot: DailyTodoSnapshot,
    nowMs: Long,
    server: String? = null,
    neighborFilter: NeighborFilter = NeighborFilter.ALL,
    onNeighborFilterChange: ((NeighborFilter) -> Unit)? = null,
    onJumpTarget: ((String) -> Unit)? = null,
    showNeighborQuickSection: Boolean = true,
    customizeOpenExternal: Boolean? = null,
    onCustomizeOpenChange: ((Boolean) -> Unit)? = null,
) {
    val context = LocalContext.current
    val languageTag = rememberChecklistLanguageTag()

    // 动态读取当前配置区服，并允许用户在面板内临时核对或切换其它区服日切桶
    val configuredServer = rememberDynamicChecklistServer(explicitServer = server)
    var userSelectedServer by rememberSaveable(configuredServer) { mutableStateOf(configuredServer) }
    val activeServer = normalizeChecklistServer(server ?: userSelectedServer)

    // 真实 10 人友邻目录与按账号隔离的结识/入住状态（与独立友邻图鉴页共享运行时存储）
    val registryState by AccountScopedStatsBus.registryState.collectAsStateWithLifecycle()
    val activeAccountId = registryState.activeAccountKey.ifBlank { "default" }
    val directoryStore = remember(context) { NeighborDirectoryRuntime.directoryStore(context) }
    val preferenceStore = remember(context) { NeighborDirectoryRuntime.preferenceStore(context) }
    val dirRevision by directoryStore.revision.collectAsStateWithLifecycle()

    val neighborCatalog by produceState<NeighborGiftCatalog?>(
        initialValue = NeighborDirectoryRuntime.cachedCatalogOrNull(),
        key1 = context,
    ) {
        if (value == null) {
            value = withContext(MaaDispatchers.IO) {
                runCatching { NeighborDirectoryRuntime.loadCatalogFromAssets(context) }
                    .onFailure { Timber.w(it, "Failed to load NeighborGiftCatalog for DailyChecklist") }
                    .getOrNull()
            }
        }
    }

    val realNeighbors = neighborCatalog?.neighbors.orEmpty()
    val dirState = remember(activeAccountId, dirRevision) { directoryStore.load(activeAccountId) }
    val foundByNeighbor = remember(activeAccountId, dirRevision) { preferenceStore.getAccountFound(activeAccountId) }
    val metNeighborIds = remember(dirState, foundByNeighbor) { dirState.effectiveMetIds(foundByNeighbor) }

    val checklistCountdown = formatResetCountdown(todoSnapshot.checklistDailyCountdownMillis(nowMs, activeServer))
    var activeCategoryWire by rememberSaveable { mutableStateOf<String?>(null) }
    val activeCategory = remember(activeCategoryWire) { ChecklistCategory.fromWire(activeCategoryWire) }
    var hideCompleted by rememberSaveable { mutableStateOf(false) }
    var internalCustomizeOpen by rememberSaveable { mutableStateOf(false) }
    val customizeOpen = customizeOpenExternal ?: internalCustomizeOpen
    val setCustomizeOpen: (Boolean) -> Unit = { open ->
        if (onCustomizeOpenChange != null) {
            onCustomizeOpenChange(open)
        } else {
            internalCustomizeOpen = open
        }
    }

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
            externalUrl = if (def.isHoyolabCheckin) resolveChecklistCheckinUrl(activeServer) else null,
            jumpTarget = resolveChecklistJumpTarget(def.id),
        )
    }
    val neighborItems = realNeighbors
        .filter { it.id in metNeighborIds }
        .map { profile ->
            val lovedNames = profile.gifts.love.take(3).map { it.name }.joinToString(" / ")
            val descText = if (lovedNames.isNotEmpty()) {
                "$neighborDailyHint · ${stringResource(R.string.daily_todo_gifts_hint, lovedNames)}"
            } else {
                neighborDailyHint
            }
            ResolvedChecklistUiItem(
                id = neighborChecklistItemId(profile.id),
                category = ChecklistCategory.NEIGHBORS,
                title = profile.names.resolve(languageTag),
                desc = descText,
                maxSteps = 1,
                resetKind = ChecklistResetKind.SERVER_DAILY,
                isCustom = false,
                jumpTarget = "neighbor:${profile.id}",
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
            server = activeServer,
            nowMs = nowMs,
        )
        countsById[item.id] = count
        if (todoSnapshot.isChecklistAutoSynced(item.id, item.resetKind, activeServer, nowMs)) {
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
                            text = "${stringResource(R.string.checklist_nav_server_fmt, stringResource(serverLabelRes(activeServer)))} · ${
                                stringResource(R.string.daily_checklist_reset_countdown_fmt, checklistCountdown)
                            }",
                            style = MaterialTheme.typography.labelSmall,
                            color = MaterialTheme.colorScheme.onSurfaceVariant,
                        )
                    }
                    Row(horizontalArrangement = Arrangement.spacedBy(MaaDesignTokens.Spacing.xs)) {
                        MaaOutlinedButton(onClick = { setCustomizeOpen(true) }) {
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
                            onClick = { DailyTodoBus.resetChecklistToday(activeServer) },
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

                // 未由外部强制锁定区服时，允许快速核对/切换 CN / Asia / Europe / America 日切桶
                if (server == null) {
                    FlowRow(
                        horizontalArrangement = Arrangement.spacedBy(MaaDesignTokens.Spacing.xs),
                        verticalArrangement = Arrangement.spacedBy(MaaDesignTokens.Spacing.xs),
                    ) {
                        for (srv in CHECKLIST_SERVERS) {
                            FilterChip(
                                selected = activeServer == srv,
                                onClick = { userSelectedServer = srv },
                                label = { Text(stringResource(serverLabelRes(srv))) },
                            )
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
                        metNeighborIds.isEmpty() &&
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
                        Row(
                            modifier = Modifier
                                .fillMaxWidth()
                                .padding(MaaDesignTokens.Spacing.md),
                            horizontalArrangement = Arrangement.SpaceBetween,
                            verticalAlignment = Alignment.CenterVertically,
                        ) {
                            Column(
                                modifier = Modifier.weight(1f),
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
                            if (onJumpTarget != null) {
                                Spacer(modifier = Modifier.width(MaaDesignTokens.Spacing.sm))
                                MaaOutlinedButton(onClick = { onJumpTarget("neighbor") }) {
                                    Text(stringResource(R.string.checklist_nav_open_neighbors))
                                }
                            }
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
                                    server = activeServer,
                                )
                            },
                            onClickStep = { step ->
                                DailyTodoBus.clickChecklistStep(
                                    itemId = item.id,
                                    stepNumber = step,
                                    maxSteps = item.maxSteps,
                                    resetKind = item.resetKind,
                                    server = activeServer,
                                )
                            },
                            onOpenExternal = { url -> openChecklistExternalUrl(context, url) },
                            onJumpTarget = onJumpTarget,
                        )
                    }
                }
            }
        }

        // 真实 10 人友邻结识/入住快捷管理区（替换旧 12 人占位目录，与独立友邻图鉴页双向实时同步）
        if (showNeighborQuickSection && realNeighbors.isNotEmpty()) {
            RealNeighborQuickSection(
                neighbors = realNeighbors,
                languageTag = languageTag,
                metIds = metNeighborIds,
                settledIds = realNeighbors.filter { it.id in metNeighborIds && dirState.isSettled(it.id) }.map { it.id }.toSet(),
                activeFilter = neighborFilter,
                onFilterChange = onNeighborFilterChange,
                onToggleMet = { id, currentlyMet ->
                    directoryStore.toggleMet(activeAccountId, id, currentlyMet)
                },
                onToggleSettled = { id, currentlySettled ->
                    directoryStore.setSettled(activeAccountId, id, !currentlySettled)
                },
                onOpenNeighborHandbook = onJumpTarget?.let { jump -> { jump("neighbor") } },
            )
        }
    }

    if (customizeOpen) {
        CustomizeChecklistDialog(
            items = allItems,
            hiddenIds = hiddenIds,
            autoSyncTasks = todoSnapshot.autoSyncTasks,
            onDismiss = { setCustomizeOpen(false) },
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
private fun RealNeighborQuickSection(
    neighbors: List<NeighborProfileData>,
    languageTag: String,
    metIds: Set<String>,
    settledIds: Set<String>,
    activeFilter: NeighborFilter,
    onFilterChange: ((NeighborFilter) -> Unit)?,
    onToggleMet: (String, Boolean) -> Unit,
    onToggleSettled: (String, Boolean) -> Unit,
    onOpenNeighborHandbook: (() -> Unit)?,
) {
    var localFilter by rememberSaveable { mutableStateOf(activeFilter.name) }
    val effectiveFilter = if (onFilterChange != null) {
        activeFilter
    } else {
        runCatching { NeighborFilter.valueOf(localFilter) }.getOrDefault(NeighborFilter.ALL)
    }
    val selectFilter: (NeighborFilter) -> Unit = { next ->
        if (onFilterChange != null) onFilterChange(next) else localFilter = next.name
    }

    val filtered = when (effectiveFilter) {
        NeighborFilter.ALL -> neighbors
        NeighborFilter.SETTLED -> neighbors.filter { it.id in settledIds }
        NeighborFilter.MET -> neighbors.filter { it.id in metIds }
        NeighborFilter.UNMET -> neighbors.filter { it.id !in metIds }
    }

    Column(verticalArrangement = Arrangement.spacedBy(MaaDesignTokens.Spacing.xs)) {
        Row(
            modifier = Modifier
                .fillMaxWidth()
                .padding(top = MaaDesignTokens.Spacing.sm),
            horizontalArrangement = Arrangement.SpaceBetween,
            verticalAlignment = Alignment.CenterVertically,
        ) {
            Text(
                text = stringResource(R.string.checklist_nav_neighbors_manage_title),
                style = MaterialTheme.typography.titleSmall,
                fontWeight = FontWeight.SemiBold,
            )
            if (onOpenNeighborHandbook != null) {
                TextButton(onClick = onOpenNeighborHandbook) {
                    Text(stringResource(R.string.checklist_nav_open_neighbors))
                    Icon(
                        imageVector = Icons.AutoMirrored.Filled.KeyboardArrowRight,
                        contentDescription = null,
                        modifier = Modifier.size(16.dp),
                    )
                }
            }
        }

        FlowRow(
            horizontalArrangement = Arrangement.spacedBy(MaaDesignTokens.Spacing.xs),
            verticalArrangement = Arrangement.spacedBy(MaaDesignTokens.Spacing.xs),
        ) {
            FilterChip(
                selected = effectiveFilter == NeighborFilter.ALL,
                onClick = { selectFilter(NeighborFilter.ALL) },
                label = { Text(stringResource(R.string.neighbor_filter_all)) },
            )
            FilterChip(
                selected = effectiveFilter == NeighborFilter.SETTLED,
                onClick = { selectFilter(NeighborFilter.SETTLED) },
                label = { Text(stringResource(R.string.neighbor_filter_settled)) },
            )
            FilterChip(
                selected = effectiveFilter == NeighborFilter.MET,
                onClick = { selectFilter(NeighborFilter.MET) },
                label = { Text(stringResource(R.string.neighbor_filter_met)) },
            )
            FilterChip(
                selected = effectiveFilter == NeighborFilter.UNMET,
                onClick = { selectFilter(NeighborFilter.UNMET) },
                label = { Text(stringResource(R.string.neighbor_filter_unmet)) },
            )
        }

        for (profile in filtered) {
            val isMet = profile.id in metIds
            val isSettled = profile.id in settledIds
            val lovedGifts = profile.gifts.love.take(3).joinToString(" / ") { it.name }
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
                            text = profile.names.resolve(languageTag),
                            style = MaterialTheme.typography.bodyLarge,
                            fontWeight = FontWeight.Medium,
                        )
                        if (lovedGifts.isNotEmpty()) {
                            Text(
                                text = stringResource(R.string.daily_todo_gifts_hint, lovedGifts),
                                style = MaterialTheme.typography.labelSmall,
                                color = MaterialTheme.colorScheme.onSurfaceVariant,
                                maxLines = 1,
                                overflow = TextOverflow.Ellipsis,
                            )
                        }
                    }
                    Row(horizontalArrangement = Arrangement.spacedBy(MaaDesignTokens.Spacing.xs)) {
                        FilterChip(
                            selected = isMet,
                            onClick = { onToggleMet(profile.id, isMet) },
                            label = { Text(stringResource(R.string.neighbor_badge_met)) },
                        )
                        FilterChip(
                            selected = isSettled,
                            onClick = { onToggleSettled(profile.id, isSettled) },
                            label = { Text(stringResource(R.string.neighbor_badge_settled)) },
                        )
                    }
                }
            }
        }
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
    onJumpTarget: ((String) -> Unit)?,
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
                } else if (onJumpTarget != null && !item.jumpTarget.isNullOrBlank()) {
                    TextButton(onClick = { onJumpTarget(item.jumpTarget) }) {
                        Text(stringResource(R.string.checklist_nav_jump_action))
                        Icon(
                            imageVector = Icons.AutoMirrored.Filled.KeyboardArrowRight,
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

@Composable
private fun rememberDynamicChecklistServer(explicitServer: String?): String {
    if (!explicitServer.isNullOrBlank()) {
        return normalizeChecklistServer(explicitServer)
    }
    val configStore = remember {
        runCatching { GlobalContext.getOrNull()?.getOrNull<UserConfigurationStore>() }.getOrNull()
    }
    if (configStore == null) {
        return DEFAULT_CHECKLIST_SERVER
    }
    val userConfig by configStore.data.collectAsStateWithLifecycle(initialValue = null)
    return remember(userConfig) {
        val pkg = GameServerPackageResolver.resolveConfiguredPackage(userConfig)
        resolveChecklistServerFromPackage(pkg)
    }
}

@Composable
private fun rememberChecklistLanguageTag(): String {
    val locales = LocalConfiguration.current.locales
    val locale = if (!locales.isEmpty) locales[0] else Locale.getDefault()
    return remember(locale) {
        when {
            locale.language.equals("en", ignoreCase = true) -> "en"
            locale.country.equals("TW", ignoreCase = true) ||
                locale.country.equals("HK", ignoreCase = true) -> "zh-TW"
            else -> "zh-CN"
        }
    }
}

private val CHECKLIST_SERVERS = listOf("cn", "asia", "europe", "america")

@StringRes
private fun serverLabelRes(server: String): Int = when (normalizeChecklistServer(server)) {
    "asia", "tw_hk_mo" -> R.string.checklist_nav_server_asia
    "europe", "eu" -> R.string.checklist_nav_server_europe
    "america", "na" -> R.string.checklist_nav_server_america
    else -> R.string.checklist_nav_server_cn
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
