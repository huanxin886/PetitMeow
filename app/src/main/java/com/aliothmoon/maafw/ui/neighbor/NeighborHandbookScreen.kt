package com.aliothmoon.maafw.ui.neighbor

import com.aliothmoon.maafw.ui.components.PetitHelpButton
import android.widget.Toast
import androidx.annotation.StringRes
import androidx.compose.foundation.BorderStroke
import androidx.compose.foundation.clickable
import androidx.compose.foundation.horizontalScroll
import androidx.compose.foundation.layout.Arrangement
import androidx.compose.foundation.layout.Box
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
import androidx.compose.foundation.layout.width
import androidx.compose.foundation.lazy.LazyColumn
import androidx.compose.foundation.lazy.items
import androidx.compose.foundation.rememberScrollState
import androidx.compose.foundation.shape.CircleShape
import androidx.compose.foundation.shape.RoundedCornerShape
import androidx.compose.foundation.verticalScroll
import androidx.compose.material.icons.Icons
import androidx.compose.material.icons.automirrored.filled.ArrowBack
import androidx.compose.material.icons.outlined.AutoAwesome
import androidx.compose.material.icons.outlined.CardGiftcard
import androidx.compose.material.icons.outlined.Check
import androidx.compose.material.icons.outlined.CheckCircle
import androidx.compose.material.icons.outlined.Checkroom
import androidx.compose.material.icons.outlined.Clear
import androidx.compose.material.icons.outlined.Groups
import androidx.compose.material.icons.outlined.Refresh
import androidx.compose.material.icons.outlined.Search
import androidx.compose.material3.AlertDialog
import androidx.compose.material3.CircularProgressIndicator
import androidx.compose.material3.ExperimentalMaterial3Api
import androidx.compose.material3.FilterChip
import androidx.compose.material3.HorizontalDivider
import androidx.compose.material3.Icon
import androidx.compose.material3.IconButton
import androidx.compose.material3.MaterialTheme
import androidx.compose.material3.OutlinedTextField
import androidx.compose.material3.PrimaryTabRow
import androidx.compose.material3.Scaffold
import androidx.compose.material3.SnackbarDuration
import androidx.compose.material3.SnackbarHost
import androidx.compose.material3.SnackbarHostState
import androidx.compose.material3.SnackbarResult
import androidx.compose.material3.Surface
import androidx.compose.material3.Tab
import androidx.compose.material3.Text
import androidx.compose.material3.TextButton
import androidx.compose.material3.TopAppBar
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
import androidx.compose.ui.platform.LocalConfiguration
import androidx.compose.ui.platform.LocalContext
import androidx.compose.ui.res.stringResource
import androidx.compose.ui.semantics.contentDescription
import androidx.compose.ui.semantics.semantics
import androidx.compose.ui.text.font.FontWeight
import androidx.compose.ui.text.style.TextOverflow
import androidx.compose.ui.unit.dp
import androidx.lifecycle.ViewModel
import androidx.lifecycle.ViewModelProvider
import androidx.lifecycle.compose.collectAsStateWithLifecycle
import androidx.lifecycle.viewmodel.compose.viewModel
import com.aliothmoon.maafw.MaaDispatchers
import com.aliothmoon.maafw.MaaFwApp
import com.aliothmoon.maafw.R
import com.aliothmoon.maafw.backpack.BackpackInventoryStore
import com.aliothmoon.maafw.living.StarAnchorPlanner
import com.aliothmoon.maafw.neighbor.FoundState
import com.aliothmoon.maafw.neighbor.GiftReaction
import com.aliothmoon.maafw.neighbor.GiftSource
import com.aliothmoon.maafw.neighbor.GiftUnlockHint
import com.aliothmoon.maafw.neighbor.NeighborGiftEntry
import com.aliothmoon.maafw.neighbor.NeighborPreferenceStore
import com.aliothmoon.maafw.neighbor.NeighborProfileData
import com.aliothmoon.maafw.neighbor.ObservedCreditOutcome
import com.aliothmoon.maafw.neighbor.PlanObjective
import com.aliothmoon.maafw.neighbor.foundState
import com.aliothmoon.maafw.neighbor.giftKey
import com.aliothmoon.maafw.stats.AccountScopedStatsBus
import com.aliothmoon.maafw.theme.MaaDesignTokens
import com.aliothmoon.maafw.theme.MaaTheme
import com.aliothmoon.maafw.theme.MaaTone
import com.aliothmoon.maafw.ui.components.MaaCard
import com.aliothmoon.maafw.ui.components.MaaEmptyState
import com.aliothmoon.maafw.ui.components.MaaOutlinedButton
import com.aliothmoon.maafw.ui.components.MaaToneBadge
import com.aliothmoon.maafw.ui.handbook.HandbookItemIcon
import com.aliothmoon.maafw.ui.handbook.HandbookProgressGroup
import com.aliothmoon.maafw.ui.handbook.HandbookProgressPill
import com.aliothmoon.maafw.ui.handbook.HandbookProgressSection
import com.aliothmoon.maafw.ui.handbook.HandbookProgressSheet
import com.aliothmoon.maafw.ui.handbook.HandbookProgressUndoState
import com.aliothmoon.maafw.ui.handbook.ProgressBatchAction
import java.util.Locale
import kotlin.math.roundToInt
import kotlinx.coroutines.withContext
import timber.log.Timber

/** 独立友邻图鉴与送礼规划页路由常量（供协调者统一接线）。 */
object NeighborHandbookRoutes {
    const val NEIGHBOR_HANDBOOK = "neighbor_handbook"
}

/** 友邻进度弹窗单条喜好编码键（格式：`neighborId|reactionKey|giftKey`）。 */
internal data class NeighborPrefItemRef(
    val neighborId: String,
    val reaction: GiftReaction,
    val giftKey: String,
) {
    val encodedId: String get() = "$neighborId|${reaction.key}|$giftKey"

    companion object {
        fun decode(encoded: String): NeighborPrefItemRef? {
            val first = encoded.indexOf('|')
            if (first <= 0) return null
            val second = encoded.indexOf('|', first + 1)
            if (second <= first + 1 || second >= encoded.lastIndex) return null
            val nbId = encoded.substring(0, first)
            val reaction = GiftReaction.fromKey(encoded.substring(first + 1, second)) ?: return null
            val key = encoded.substring(second + 1)
            return NeighborPrefItemRef(nbId, reaction, key)
        }
    }
}

/** 单次友邻喜好批量操作的可还原快照（同时保留每条喜好的三态 `Boolean?` 与因全选自动结识的撤销句柄）。 */
internal data class NeighborPrefRichUndoSnapshot(
    val previousPrefValues: Map<String, Boolean?>,
    val metUndoHandle: NeighborMetUndoHandle?,
)

/**
 * 友邻页头进度明细批量全选/清空与原位撤销控制器（严格对齐上游 PR #1903）：
 * - 按账号隔离撤销栈；
 * - `SELECT_ALL` 将目标喜好全部标为 `true`（已解锁）并把涉及的未结识友邻标为已结识；
 * - `CLEAR_ALL` 将目标喜好全部标为 `false`（未解锁），同时**保持原结识状态不动**；
 * - `UNDO` 精确还原每条喜好原来的 `true`（已解锁）/ `false`（未解锁）/ `null`（未记录）三态，
 *   并还原 `SELECT_ALL` 触发的结识态变更；
 * - 互不重叠的分组独立保留撤销；跨重叠分组（如单人组与反应类型组/整本）后操作自动失效较早的重叠撤销。
 */
internal class NeighborProgressBatchUndoController {
    private val undoByAccount = LinkedHashMap<String, HandbookProgressUndoState>()
    private val richByAccount = LinkedHashMap<String, MutableMap<String, NeighborPrefRichUndoSnapshot>>()

    fun undoStateFor(accountId: String): HandbookProgressUndoState =
        undoByAccount[accountId] ?: HandbookProgressUndoState.EMPTY

    fun applyBatch(
        accountId: String,
        targetKey: String,
        itemIds: List<String>,
        action: ProgressBatchAction,
        currentUnlockedIds: Set<String>,
        effectiveMetIds: Set<String>,
        preferenceStore: NeighborPreferenceStore,
        directoryStore: NeighborDirectoryStore,
    ): Boolean {
        val refs = itemIds.mapNotNull { id -> NeighborPrefItemRef.decode(id)?.let { id to it } }
        if (refs.isEmpty()) return false
        val prevUndo = undoStateFor(accountId)
        val prevValues = LinkedHashMap<String, Boolean?>(refs.size)
        val affectedNeighborIds = LinkedHashSet<String>()
        var hasEffectiveChange = false

        for ((encoded, ref) in refs) {
            val prevVal = preferenceStore.getPreference(accountId, ref.neighborId, ref.reaction, ref.giftKey)
            prevValues[encoded] = prevVal
            affectedNeighborIds.add(ref.neighborId)
            val targetBool = action == ProgressBatchAction.SELECT_ALL
            if (prevVal != targetBool) {
                hasEffectiveChange = true
            }
        }
        val unmetToMarkMet = if (action == ProgressBatchAction.SELECT_ALL) {
            affectedNeighborIds.filter { it !in effectiveMetIds }
        } else {
            emptyList()
        }
        if (!hasEffectiveChange && unmetToMarkMet.isEmpty()) return false

        // 记录标准 HandbookProgressUndoState 以沿用重叠分组自动失效语义
        val targetSet = refs.mapTo(LinkedHashSet()) { it.first }
        val (recordedUndo, _) = prevUndo.recordOperation(
            targetKey = targetKey,
            itemIds = refs.map { it.first },
            currentCollectedIds = currentUnlockedIds,
            action = action,
        )
        // 若由未记录(null)批量清空为未解锁(false)或为未结识友邻解锁，即使 currentUnlockedIds 未变也应保留原位撤销入口
        val effectiveUndo = if (recordedUndo.canUndo(targetKey)) {
            recordedUndo
        } else {
            val nextEntries = LinkedHashMap(prevUndo.entriesByTargetKey.filter { (k, e) ->
                k != targetKey && e.affectedItemIds.none { it in targetSet }
            })
            nextEntries[targetKey] = com.aliothmoon.maafw.ui.handbook.ProgressBatchUndoEntry(
                targetKey = targetKey,
                affectedItemIds = targetSet,
                previousStates = refs.associate { (id, _) -> id to (id in currentUnlockedIds) },
                action = action,
            )
            HandbookProgressUndoState(nextEntries)
        }

        val targetBool = action == ProgressBatchAction.SELECT_ALL
        val appliedPrefRefs = ArrayList<Pair<String, NeighborPrefItemRef>>(refs.size)
        for ((encoded, ref) in refs) {
            val ok = preferenceStore.setPreference(accountId, ref.neighborId, ref.reaction, ref.giftKey, targetBool)
            if (!ok) {
                for ((prevEncoded, prevRef) in appliedPrefRefs) {
                    preferenceStore.setPreference(
                        accountId,
                        prevRef.neighborId,
                        prevRef.reaction,
                        prevRef.giftKey,
                        prevValues[prevEncoded],
                    )
                }
                return false
            }
            appliedPrefRefs.add(encoded to ref)
        }

        val metUndoHandle = if (unmetToMarkMet.isNotEmpty()) {
            val metMut = directoryStore.batchSetMet(accountId, unmetToMarkMet, met = true)
            if (!metMut.writeResult.ok) {
                for ((prevEncoded, prevRef) in appliedPrefRefs) {
                    preferenceStore.setPreference(
                        accountId,
                        prevRef.neighborId,
                        prevRef.reaction,
                        prevRef.giftKey,
                        prevValues[prevEncoded],
                    )
                }
                return false
            }
            metMut.undoHandle
        } else {
            null
        }

        undoByAccount[accountId] = effectiveUndo
        val richMap = richByAccount.getOrPut(accountId) { LinkedHashMap() }
        // 清理已失效的重叠快照，确保 richMap 与 effectiveUndo 严格同步
        richMap.keys.retainAll(effectiveUndo.entriesByTargetKey.keys)
        richMap[targetKey] = NeighborPrefRichUndoSnapshot(
            previousPrefValues = prevValues,
            metUndoHandle = metUndoHandle,
        )
        return true
    }

    fun undoBatch(
        accountId: String,
        targetKey: String,
        currentUnlockedIds: Set<String>,
        preferenceStore: NeighborPreferenceStore,
        directoryStore: NeighborDirectoryStore,
    ): Boolean {
        val prevUndo = undoStateFor(accountId)
        val outcome = prevUndo.undoOperation(targetKey, currentUnlockedIds) ?: return false
        val rich = richByAccount[accountId]?.get(targetKey) ?: return false

        for ((encoded, prevVal) in rich.previousPrefValues) {
            val ref = NeighborPrefItemRef.decode(encoded) ?: continue
            preferenceStore.setPreference(accountId, ref.neighborId, ref.reaction, ref.giftKey, prevVal)
        }
        rich.metUndoHandle?.let { directoryStore.undoMet(it) }

        val (nextUndo, _) = outcome
        undoByAccount[accountId] = nextUndo
        richByAccount[accountId]?.keys?.retainAll(nextUndo.entriesByTargetKey.keys)
        return true
    }

    fun invalidateExternal(accountId: String, changedItemIds: Set<String>) {
        if (changedItemIds.isEmpty()) return
        val existing = undoByAccount[accountId] ?: return
        val next = existing.invalidateForExternalChange(changedItemIds)
        undoByAccount[accountId] = next
        richByAccount[accountId]?.keys?.retainAll(next.entriesByTargetKey.keys)
    }
}

/** 汇总所有友邻的喜好编码列表与当前已解锁编码集合（未结识计 0，对齐 PR #1903）。 */
internal fun collectNeighborPreferenceProgress(
    neighbors: List<NeighborProfileData>,
    effectiveMetIds: Set<String>,
    foundByNeighbor: Map<String, Map<GiftReaction, Map<String, Boolean>>>,
): Pair<List<String>, Set<String>> {
    val allIds = ArrayList<String>(128)
    val unlockedIds = LinkedHashSet<String>()
    for (neighbor in neighbors) {
        val isMet = neighbor.id in effectiveMetIds
        val found = foundByNeighbor[neighbor.id]
        for (reaction in GiftReaction.entries) {
            for (gift in neighbor.gifts.entriesFor(reaction)) {
                val key = giftKey(gift)
                val encoded = NeighborPrefItemRef(neighbor.id, reaction, key).encodedId
                allIds.add(encoded)
                if (isMet && foundState(found, reaction, key) == FoundState.FOUND) {
                    unlockedIds.add(encoded)
                }
            }
        }
    }
    return allIds to unlockedIds
}

/**
 * 独立友邻图鉴与实测送礼规划页（真实 10 人 `NeighborGiftCatalog` + `NeighborGiftPlanEngine` #1904 + 点头像直切结识 #1902）。
 */
@OptIn(ExperimentalMaterial3Api::class)
@Composable
fun NeighborHandbookScreen(
    onBack: () -> Unit,
    modifier: Modifier = Modifier,
    initialTab: NeighborHandbookTab = NeighborHandbookTab.BROWSE,
    initialNeighborId: String? = null,
    preferenceStore: NeighborPreferenceStore? = null,
    directoryStore: NeighborDirectoryStore? = null,
    backpackStore: BackpackInventoryStore? = null,
    textMatcher: (candidate: String, query: String) -> Boolean = StarAnchorPlanner::defaultTextMatcher,
    onJumpToStarsea: ((isletId: String) -> Unit)? = null,
    onJumpToRecipe: ((recipeId: String) -> Unit)? = null,
) {
    val context = LocalContext.current
    val languageTag = rememberNeighborLanguageTag()
    val registryState by AccountScopedStatsBus.registryState.collectAsStateWithLifecycle()
    val activeAccountId = registryState.activeAccountKey.ifBlank { "default" }

    val resolvedPrefStore = remember(preferenceStore, context) {
        preferenceStore ?: NeighborDirectoryRuntime.preferenceStore(context)
    }
    val resolvedDirStore = remember(directoryStore, context) {
        directoryStore ?: NeighborDirectoryRuntime.directoryStore(context)
    }
    val resolvedBackpackStore = remember(backpackStore, context) {
        backpackStore ?: (context.applicationContext as? MaaFwApp)?.getOrCreateBackpackInventoryStore(deferInitialLoad = true)
    }
    val backpackState = resolvedBackpackStore?.state?.collectAsStateWithLifecycle()?.value

    val vm: NeighborHandbookViewModel = viewModel(
        factory = remember(resolvedPrefStore, resolvedDirStore, textMatcher, initialTab, initialNeighborId) {
            object : ViewModelProvider.Factory {
                @Suppress("UNCHECKED_CAST")
                override fun <T : ViewModel> create(modelClass: Class<T>): T =
                    NeighborHandbookViewModel(
                        preferenceStore = resolvedPrefStore,
                        directoryStore = resolvedDirStore,
                        textMatcher = textMatcher,
                        initialTab = initialTab,
                        initialNeighborId = initialNeighborId,
                    ) as T
            }
        },
    )

    val uiState by vm.uiState.collectAsStateWithLifecycle()
    val snackbarHostState = remember { SnackbarHostState() }
    var progressSheetOpen by remember { mutableStateOf(false) }
    val progressUndoController = remember { NeighborProgressBatchUndoController() }
    var progressUndoRevision by remember { mutableIntStateOf(0) }
    val (allPrefIds, unlockedPrefIds) = remember(
        uiState.catalog,
        uiState.effectiveMetIds,
        uiState.foundByNeighbor,
    ) {
        val neighbors = uiState.catalog?.neighbors.orEmpty()
        collectNeighborPreferenceProgress(neighbors, uiState.effectiveMetIds, uiState.foundByNeighbor)
    }
    var lastObservedUnlocked by remember(activeAccountId) { mutableStateOf<Set<String>?>(null) }
    var skipNextExternalInvalidation by remember(activeAccountId) { mutableStateOf(false) }
    LaunchedEffect(activeAccountId, unlockedPrefIds) {
        val prev = lastObservedUnlocked
        lastObservedUnlocked = unlockedPrefIds
        if (skipNextExternalInvalidation) {
            skipNextExternalInvalidation = false
            return@LaunchedEffect
        }
        if (prev != null && prev != unlockedPrefIds) {
            val diff = (prev - unlockedPrefIds) + (unlockedPrefIds - prev)
            progressUndoController.invalidateExternal(activeAccountId, diff)
            progressUndoRevision++
        }
    }

    LaunchedEffect(context, vm, resolvedBackpackStore) {
        val loadedBackpack = withContext(MaaDispatchers.IO) {
            resolvedBackpackStore?.ensureLoaded()
        }
        if (uiState.catalog == null) {
            val catalog = withContext(MaaDispatchers.IO) {
                runCatching { NeighborDirectoryRuntime.loadCatalogFromAssets(context) }
                    .onFailure { Timber.e(it, "Failed to load NeighborGiftCatalog") }
                    .getOrNull()
            }
            if (catalog != null) {
                vm.setCatalog(
                    catalog = catalog,
                    accountId = activeAccountId,
                    languageTag = languageTag,
                    backpackState = loadedBackpack ?: backpackState,
                )
            }
        }
    }

    LaunchedEffect(activeAccountId, languageTag, backpackState, uiState.catalog) {
        if (uiState.catalog != null) {
            vm.syncContext(
                accountId = activeAccountId,
                languageTag = languageTag,
                backpackState = backpackState,
            )
        }
    }

    LaunchedEffect(uiState.storageErrorMessage) {
        val err = uiState.storageErrorMessage ?: return@LaunchedEffect
        Toast.makeText(context, err, Toast.LENGTH_SHORT).show()
        vm.clearStorageError()
    }

    val undoActionLabel = stringResource(R.string.neighbor_hb_plan_undo)
    val undoBannerMessage = uiState.undoBanner?.let { banner ->
        when (banner) {
            is NeighborUndoBanner.MetToggle -> when {
                banner.affectedCount == 1 && banner.singleNeighborName != null && banner.markedMet ->
                    stringResource(R.string.neighbor_hb_undo_met_single_fmt, banner.singleNeighborName)
                banner.affectedCount == 1 && banner.singleNeighborName != null ->
                    stringResource(R.string.neighbor_hb_undo_unmet_single_fmt, banner.singleNeighborName)
                else ->
                    stringResource(R.string.neighbor_hb_undo_met_batch_fmt, banner.affectedCount)
            }
            is NeighborUndoBanner.PreferenceFound ->
                stringResource(R.string.neighbor_hb_undo_pref_found_fmt, banner.neighborName, banner.giftName)
        }
    }
    LaunchedEffect(uiState.undoBanner) {
        val msg = undoBannerMessage ?: return@LaunchedEffect
        snackbarHostState.currentSnackbarData?.dismiss()
        val result = snackbarHostState.showSnackbar(
            message = msg,
            actionLabel = undoActionLabel,
            duration = SnackbarDuration.Short,
        )
        if (result == SnackbarResult.ActionPerformed) {
            vm.performUndo()
        } else {
            vm.dismissUndoBanner()
        }
    }

    Scaffold(
        modifier = modifier.fillMaxSize(),
        containerColor = MaterialTheme.colorScheme.background,
        snackbarHost = { SnackbarHost(hostState = snackbarHostState) },
        topBar = {
            TopAppBar(
                title = {
                    Row(
                        verticalAlignment = Alignment.CenterVertically,
                        horizontalArrangement = Arrangement.spacedBy(8.dp),
                    ) {
                        Text(
                            text = stringResource(R.string.neighbor_hb_title),
                            maxLines = 1,
                            overflow = TextOverflow.Ellipsis,
                        )
                        HandbookProgressPill(
                            label = stringResource(R.string.hb_exp_progress_pill_prefs),
                            collected = if (!uiState.isLoading) unlockedPrefIds.size else null,
                            total = allPrefIds.size,
                            onClick = { progressSheetOpen = true },
                        )
                    }
                },
                navigationIcon = {
                    IconButton(onClick = onBack) {
                        Icon(
                            imageVector = Icons.AutoMirrored.Filled.ArrowBack,
                            contentDescription = stringResource(R.string.starsea_detail_close),
                        )
                    }
                },
                actions = {
                    PetitHelpButton(workbenchId = "neighbors")
                },
            )
        },
    ) { innerPadding ->
        Column(
            modifier = Modifier
                .fillMaxSize()
                .padding(innerPadding),
        ) {
            PrimaryTabRow(selectedTabIndex = uiState.activeTab.ordinal) {
                for (tab in NeighborHandbookTab.entries) {
                    Tab(
                        selected = uiState.activeTab == tab,
                        onClick = { vm.selectTab(tab) },
                        text = { Text(stringResource(neighborTabLabelRes(tab))) },
                    )
                }
            }

            if (uiState.isLoading) {
                Box(
                    modifier = Modifier.fillMaxSize(),
                    contentAlignment = Alignment.Center,
                ) {
                    CircularProgressIndicator()
                }
            } else {
                when (uiState.activeTab) {
                    NeighborHandbookTab.BROWSE -> NeighborBrowseTab(state = uiState, vm = vm)
                    NeighborHandbookTab.GIFT_PLAN -> NeighborGiftPlanTab(state = uiState, vm = vm)
                }
            }
        }
    }

    // 页头进度明细弹窗 (#1903)：按友邻与按反应类型双视角批量全选/清空与原位撤销
    if (progressSheetOpen && !uiState.isLoading) {
        val catalog = uiState.catalog
        if (catalog != null) {
            val undoState = remember(progressUndoRevision, activeAccountId) {
                progressUndoController.undoStateFor(activeAccountId)
            }
            val neighborGroups = catalog.neighbors.map { profile ->
                val isMet = profile.id in uiState.effectiveMetIds
                val hasRecord = uiState.foundByNeighbor[profile.id] != null
                val suffix = when {
                    !isMet -> " (${stringResource(R.string.hb_exp_neighbor_unmet)})"
                    !hasRecord -> " (?)"
                    else -> ""
                }
                val ids = buildList {
                    for (reaction in GiftReaction.entries) {
                        for (gift in profile.gifts.entriesFor(reaction)) {
                            add(NeighborPrefItemRef(profile.id, reaction, giftKey(gift)).encodedId)
                        }
                    }
                }
                HandbookProgressGroup(
                    id = profile.id,
                    sectionKey = "neighbor",
                    title = profile.names.resolve(uiState.languageTag) + suffix,
                    itemIds = ids,
                )
            }
            val reactionGroups = GiftReaction.entries.map { reaction ->
                val ids = buildList {
                    for (profile in catalog.neighbors) {
                        for (gift in profile.gifts.entriesFor(reaction)) {
                            add(NeighborPrefItemRef(profile.id, reaction, giftKey(gift)).encodedId)
                        }
                    }
                }
                val titleRes = when (reaction) {
                    GiftReaction.LOVE -> R.string.hb_exp_reaction_love
                    GiftReaction.LIKE -> R.string.hb_exp_reaction_like
                    GiftReaction.DISLIKE -> R.string.hb_exp_reaction_dislike
                }
                HandbookProgressGroup(
                    id = reaction.key,
                    sectionKey = "reaction",
                    title = stringResource(titleRes),
                    itemIds = ids,
                )
            }
            val sections = listOf(
                HandbookProgressSection("neighbor", stringResource(R.string.hb_exp_progress_sec_by_neighbor), neighborGroups),
                HandbookProgressSection("reaction", stringResource(R.string.hb_exp_progress_sec_by_reaction), reactionGroups),
            )
            HandbookProgressSheet(
                title = stringResource(R.string.hb_exp_progress_sheet_neighbor),
                allItemIds = allPrefIds,
                collectedIds = unlockedPrefIds,
                sections = sections,
                undoState = undoState,
                onApplyBatch = { targetKey, itemIds, action ->
                    val applied = progressUndoController.applyBatch(
                        accountId = activeAccountId,
                        targetKey = targetKey,
                        itemIds = itemIds,
                        action = action,
                        currentUnlockedIds = unlockedPrefIds,
                        effectiveMetIds = uiState.effectiveMetIds,
                        preferenceStore = resolvedPrefStore,
                        directoryStore = resolvedDirStore,
                    )
                    if (applied) {
                        skipNextExternalInvalidation = true
                        progressUndoRevision++
                        vm.syncContext(activeAccountId, languageTag, backpackState)
                    }
                },
                onUndoBatch = { targetKey ->
                    val undone = progressUndoController.undoBatch(
                        accountId = activeAccountId,
                        targetKey = targetKey,
                        currentUnlockedIds = unlockedPrefIds,
                        preferenceStore = resolvedPrefStore,
                        directoryStore = resolvedDirStore,
                    )
                    if (undone) {
                        skipNextExternalInvalidation = true
                        progressUndoRevision++
                        vm.syncContext(activeAccountId, languageTag, backpackState)
                    }
                },
                onDismiss = { progressSheetOpen = false },
            )
        }
    }

    uiState.inspectedNeighbor?.let { neighbor ->
        NeighborDetailDialog(
            neighbor = neighbor,
            state = uiState,
            vm = vm,
            onDismiss = { vm.inspectNeighbor(null) },
            onJumpToStarsea = onJumpToStarsea,
            onJumpToRecipe = onJumpToRecipe,
        )
    }

    uiState.inspectedPreference?.let { sheet ->
        PreferenceDetailDialog(
            sheet = sheet,
            onDismiss = vm::closePreferenceSheet,
        )
    }
}

@OptIn(ExperimentalLayoutApi::class)
@Composable
private fun NeighborBrowseTab(
    state: NeighborHandbookUiState,
    vm: NeighborHandbookViewModel,
) {
    val horizontalPad = MaaTheme.style.layout.pageHorizontalPadding
    val allVisibleMet = state.visibleNeighbors.isNotEmpty() && state.visibleNeighbors.all { it.isMet }

    LazyColumn(
        modifier = Modifier.fillMaxSize(),
        contentPadding = PaddingValues(
            start = horizontalPad,
            end = horizontalPad,
            top = MaaDesignTokens.Spacing.sm,
            bottom = MaaDesignTokens.Spacing.xxl,
        ),
        verticalArrangement = Arrangement.spacedBy(MaaDesignTokens.Spacing.sm),
    ) {
        item(key = "nb_browse_header") {
            MaaCard {
                Row(
                    modifier = Modifier.fillMaxWidth(),
                    horizontalArrangement = Arrangement.SpaceBetween,
                    verticalAlignment = Alignment.CenterVertically,
                ) {
                    MaaToneBadge(
                        text = stringResource(
                            R.string.neighbor_hb_progress_met_fmt,
                            state.metCount,
                            state.totalNeighborsCount,
                        ),
                        tone = MaaTheme.palette.success,
                    )
                    if (state.visibleNeighbors.isNotEmpty()) {
                        MaaOutlinedButton(
                            onClick = { vm.batchSetVisibleMet(!allVisibleMet) },
                            contentPadding = PaddingValues(horizontal = 10.dp, vertical = 4.dp),
                        ) {
                            Text(
                                text = stringResource(
                                    if (allVisibleMet) {
                                        R.string.neighbor_hb_batch_clear_met
                                    } else {
                                        R.string.neighbor_hb_batch_mark_met
                                    },
                                ),
                                style = MaterialTheme.typography.labelSmall,
                            )
                        }
                    }
                }

                OutlinedTextField(
                    value = state.query,
                    onValueChange = vm::updateQuery,
                    placeholder = { Text(stringResource(R.string.neighbor_hb_search_hint)) },
                    leadingIcon = { Icon(Icons.Outlined.Search, contentDescription = null) },
                    trailingIcon = {
                        if (state.query.isNotEmpty()) {
                            IconButton(onClick = { vm.updateQuery("") }) {
                                Icon(Icons.Outlined.Clear, contentDescription = null)
                            }
                        }
                    },
                    singleLine = true,
                    modifier = Modifier.fillMaxWidth(),
                )

                FlowRow(
                    horizontalArrangement = Arrangement.spacedBy(MaaDesignTokens.Spacing.xs),
                    verticalArrangement = Arrangement.spacedBy(MaaDesignTokens.Spacing.xs),
                ) {
                    FilterChip(
                        selected = state.browseFilter == NeighborBrowseFilter.ALL,
                        onClick = { vm.selectBrowseFilter(NeighborBrowseFilter.ALL) },
                        label = { Text("${stringResource(R.string.neighbor_hb_filter_all)} (${state.totalNeighborsCount})") },
                    )
                    FilterChip(
                        selected = state.browseFilter == NeighborBrowseFilter.UNMET,
                        onClick = { vm.selectBrowseFilter(NeighborBrowseFilter.UNMET) },
                        label = { Text("${stringResource(R.string.neighbor_hb_filter_unmet)} (${state.totalNeighborsCount - state.metCount})") },
                    )
                    FilterChip(
                        selected = state.browseFilter == NeighborBrowseFilter.MET,
                        onClick = { vm.selectBrowseFilter(NeighborBrowseFilter.MET) },
                        label = { Text("${stringResource(R.string.neighbor_hb_filter_met)} (${state.metCount})") },
                    )
                    FilterChip(
                        selected = state.browseFilter == NeighborBrowseFilter.SETTLED,
                        onClick = { vm.selectBrowseFilter(NeighborBrowseFilter.SETTLED) },
                        label = { Text("${stringResource(R.string.neighbor_hb_filter_settled)} (${state.settledCount})") },
                    )
                }

                Text(
                    text = stringResource(R.string.neighbor_hb_avatar_hint),
                    style = MaterialTheme.typography.labelSmall,
                    color = MaterialTheme.colorScheme.onSurfaceVariant,
                )
            }
        }

        if (state.visibleNeighbors.isEmpty()) {
            item(key = "nb_browse_empty") {
                MaaCard {
                    MaaEmptyState(
                        icon = Icons.Outlined.Groups,
                        title = stringResource(R.string.neighbor_hb_empty_results),
                        hint = "",
                        modifier = Modifier.padding(vertical = MaaDesignTokens.Spacing.lg),
                    )
                }
            }
        } else {
            items(items = state.visibleNeighbors, key = { "nb_card_${it.profile.id}" }) { card ->
                NeighborBrowseCard(
                    item = card,
                    languageTag = state.languageTag,
                    onToggleMet = { vm.toggleMet(card.profile.id) },
                    onOpenDetail = { vm.inspectNeighbor(card.profile.id) },
                )
            }
        }
    }
}

@OptIn(ExperimentalLayoutApi::class)
@Composable
private fun NeighborBrowseCard(
    item: NeighborCardUiItem,
    languageTag: String,
    onToggleMet: () -> Unit,
    onOpenDetail: () -> Unit,
) {
    val profile = item.profile
    val displayName = profile.names.resolve(languageTag)
    val avatarCd = stringResource(R.string.neighbor_hb_avatar_toggle_cd, displayName)

    MaaCard(
        modifier = Modifier.clickable(onClick = onOpenDetail),
    ) {
        Row(
            modifier = Modifier.fillMaxWidth(),
            horizontalArrangement = Arrangement.spacedBy(MaaDesignTokens.Spacing.md),
            verticalAlignment = Alignment.Top,
        ) {
            // PR #1902：点头像直接切换结识态，不触发详情弹窗
            Surface(
                onClick = onToggleMet,
                shape = CircleShape,
                color = if (item.isMet) {
                    MaterialTheme.colorScheme.primaryContainer
                } else {
                    MaterialTheme.colorScheme.surfaceVariant
                },
                border = BorderStroke(
                    width = if (item.isMet) 2.dp else 1.dp,
                    color = if (item.isMet) MaterialTheme.colorScheme.primary else MaterialTheme.colorScheme.outline,
                ),
                modifier = Modifier
                    .size(58.dp)
                    .semantics { contentDescription = avatarCd },
            ) {
                Box(contentAlignment = Alignment.Center) {
                    HandbookItemIcon(
                        itemName = profile.names.zhCn,
                        size = 48.dp,
                        locked = !item.isMet,
                        modifier = Modifier.clip(CircleShape),
                        fallback = {
                            Icon(
                                imageVector = Icons.Outlined.Groups,
                                contentDescription = null,
                                tint = MaterialTheme.colorScheme.onSurfaceVariant,
                                modifier = Modifier.size(28.dp),
                            )
                        },
                    )
                    if (item.isMet) {
                        Surface(
                            shape = CircleShape,
                            color = MaterialTheme.colorScheme.primary,
                            modifier = Modifier
                                .align(Alignment.BottomEnd)
                                .padding(2.dp)
                                .size(18.dp),
                        ) {
                            Box(contentAlignment = Alignment.Center) {
                                Icon(
                                    imageVector = Icons.Outlined.Check,
                                    contentDescription = null,
                                    tint = MaterialTheme.colorScheme.onPrimary,
                                    modifier = Modifier.size(12.dp),
                                )
                            }
                        }
                    }
                }
            }

            Column(
                modifier = Modifier.weight(1f),
                verticalArrangement = Arrangement.spacedBy(MaaDesignTokens.Spacing.xs),
            ) {
                Row(
                    modifier = Modifier.fillMaxWidth(),
                    horizontalArrangement = Arrangement.SpaceBetween,
                    verticalAlignment = Alignment.CenterVertically,
                ) {
                    Column(modifier = Modifier.weight(1f)) {
                        Text(
                            text = if (profile.nickname.isNotBlank()) "$displayName · ${profile.nickname}" else displayName,
                            style = MaterialTheme.typography.titleMedium,
                            fontWeight = FontWeight.Bold,
                            maxLines = 1,
                            overflow = TextOverflow.Ellipsis,
                        )
                        val foundText = item.foundCount?.let { fc ->
                            stringResource(R.string.neighbor_hb_found_progress_fmt, fc.found, fc.total)
                        } ?: stringResource(R.string.neighbor_hb_found_unrecorded)
                        Text(
                            text = foundText,
                            style = MaterialTheme.typography.labelSmall,
                            color = MaterialTheme.colorScheme.onSurfaceVariant,
                        )
                    }
                    Row(horizontalArrangement = Arrangement.spacedBy(MaaDesignTokens.Spacing.xxs)) {
                        if (item.isSettled) {
                            MaaToneBadge(
                                text = stringResource(R.string.neighbor_hb_badge_settled),
                                tone = MaaTheme.palette.success,
                            )
                        }
                        profile.bodySize?.let { sz ->
                            NeighborSmallPill(stringResource(R.string.neighbor_hb_size_badge_fmt, sz.letter))
                        }
                    }
                }

                FlowRow(
                    horizontalArrangement = Arrangement.spacedBy(MaaDesignTokens.Spacing.xs),
                    verticalArrangement = Arrangement.spacedBy(MaaDesignTokens.Spacing.xs),
                ) {
                    profile.birthday?.let { bd ->
                        if (bd.month > 0 && bd.day > 0) {
                            NeighborSmallPill(stringResource(R.string.neighbor_hb_birthday_fmt, bd.month, bd.day))
                        }
                    }
                    for (hobby in profile.hobbies.take(3)) {
                        NeighborSmallPill(hobby)
                    }
                }
            }
        }
    }
}

@OptIn(ExperimentalLayoutApi::class)
@Composable
private fun NeighborGiftPlanTab(
    state: NeighborHandbookUiState,
    vm: NeighborHandbookViewModel,
) {
    val horizontalPad = MaaTheme.style.layout.pageHorizontalPadding

    LazyColumn(
        modifier = Modifier.fillMaxSize(),
        contentPadding = PaddingValues(
            start = horizontalPad,
            end = horizontalPad,
            top = MaaDesignTokens.Spacing.sm,
            bottom = MaaDesignTokens.Spacing.xxl,
        ),
        verticalArrangement = Arrangement.spacedBy(MaaDesignTokens.Spacing.sm),
    ) {
        item(key = "gift_plan_controls") {
            MaaCard {
                FlowRow(
                    horizontalArrangement = Arrangement.spacedBy(MaaDesignTokens.Spacing.xs),
                    verticalArrangement = Arrangement.spacedBy(MaaDesignTokens.Spacing.xs),
                ) {
                    FilterChip(
                        selected = state.directoryState.planObjective == PlanObjective.COST,
                        onClick = { vm.setPlanObjective(PlanObjective.COST) },
                        label = { Text(stringResource(R.string.neighbor_hb_plan_objective_cost)) },
                    )
                    FilterChip(
                        selected = state.directoryState.planObjective == PlanObjective.VISITS,
                        onClick = { vm.setPlanObjective(PlanObjective.VISITS) },
                        label = { Text(stringResource(R.string.neighbor_hb_plan_objective_visits)) },
                    )
                    FilterChip(
                        selected = state.directoryState.giveLast,
                        onClick = vm::toggleGiveLast,
                        label = { Text(stringResource(R.string.neighbor_hb_plan_give_last)) },
                    )
                }

                if (state.waitingRows.isNotEmpty()) {
                    Text(
                        text = stringResource(
                            R.string.neighbor_hb_plan_summary_fmt,
                            state.waitingRows.size,
                            state.freshChoiceCount,
                            state.giftPlan.visits,
                            state.giftPlan.cost.roundToInt(),
                        ),
                        style = MaterialTheme.typography.bodySmall,
                        fontWeight = FontWeight.Medium,
                        color = MaterialTheme.colorScheme.primary,
                    )
                }

                if (state.awayNeighbors.isNotEmpty()) {
                    HorizontalDivider()
                    Text(
                        text = stringResource(R.string.neighbor_hb_plan_away_title),
                        style = MaterialTheme.typography.labelSmall,
                        color = MaterialTheme.colorScheme.onSurfaceVariant,
                    )
                    FlowRow(
                        horizontalArrangement = Arrangement.spacedBy(MaaDesignTokens.Spacing.xs),
                        verticalArrangement = Arrangement.spacedBy(MaaDesignTokens.Spacing.xs),
                    ) {
                        for (away in state.awayNeighbors) {
                            FilterChip(
                                selected = false,
                                onClick = { vm.setSettled(away.id, true) },
                                label = { Text(away.names.resolve(state.languageTag)) },
                            )
                        }
                    }
                }
            }
        }

        if (state.waitingRows.isEmpty() && state.sentRows.isEmpty()) {
            item(key = "gift_plan_empty") {
                MaaCard {
                    MaaEmptyState(
                        icon = Icons.Outlined.CardGiftcard,
                        title = stringResource(R.string.neighbor_hb_plan_empty),
                        hint = "",
                        modifier = Modifier.padding(vertical = MaaDesignTokens.Spacing.lg),
                    )
                }
            }
        } else {
            items(items = state.waitingRows, key = { "wait_${it.neighbor.id}" }) { row ->
                WaitingGiftPlanCard(
                    row = row,
                    languageTag = state.languageTag,
                    vm = vm,
                )
            }
            items(items = state.sentRows, key = { "sent_${it.neighbor.id}" }) { row ->
                MaaCard {
                    Row(
                        modifier = Modifier.fillMaxWidth(),
                        horizontalArrangement = Arrangement.SpaceBetween,
                        verticalAlignment = Alignment.CenterVertically,
                    ) {
                        Row(
                            horizontalArrangement = Arrangement.spacedBy(MaaDesignTokens.Spacing.sm),
                            verticalAlignment = Alignment.CenterVertically,
                            modifier = Modifier.weight(1f),
                        ) {
                            Icon(
                                imageVector = Icons.Outlined.CheckCircle,
                                contentDescription = null,
                                tint = MaterialTheme.colorScheme.primary,
                                modifier = Modifier.size(20.dp),
                            )
                            Column {
                                Text(
                                    text = row.neighbor.names.resolve(state.languageTag),
                                    style = MaterialTheme.typography.titleSmall,
                                    fontWeight = FontWeight.Bold,
                                )
                                Text(
                                    text = if (!row.sentGiftName.isNullOrBlank()) {
                                        stringResource(R.string.neighbor_hb_plan_sent_today_fmt, row.sentGiftName)
                                    } else {
                                        stringResource(R.string.neighbor_hb_plan_sent_today_other)
                                    },
                                    style = MaterialTheme.typography.bodySmall,
                                    color = MaterialTheme.colorScheme.onSurfaceVariant,
                                )
                            }
                        }
                        TextButton(onClick = { vm.undoGiftSent(row.neighbor.id) }) {
                            Text(stringResource(R.string.neighbor_hb_plan_undo))
                        }
                    }
                }
            }
        }

        if (state.outfitsToPrepare.isNotEmpty()) {
            item(key = "later_outfits_header") {
                Column(
                    modifier = Modifier.padding(top = MaaDesignTokens.Spacing.sm),
                    verticalArrangement = Arrangement.spacedBy(MaaDesignTokens.Spacing.xxs),
                ) {
                    Text(
                        text = stringResource(R.string.neighbor_hb_plan_later_title),
                        style = MaterialTheme.typography.titleSmall,
                        fontWeight = FontWeight.Bold,
                    )
                    Text(
                        text = stringResource(R.string.neighbor_hb_plan_later_hint),
                        style = MaterialTheme.typography.labelSmall,
                        color = MaterialTheme.colorScheme.onSurfaceVariant,
                    )
                }
            }
            items(
                items = state.outfitsToPrepare,
                key = { "prep_${it.neighbor.id}_${it.outfit.gift}_${it.outfit.item.id}" },
            ) { prep ->
                MaaCard {
                    Row(
                        modifier = Modifier.fillMaxWidth(),
                        horizontalArrangement = Arrangement.SpaceBetween,
                        verticalAlignment = Alignment.CenterVertically,
                    ) {
                        Column(
                            modifier = Modifier.weight(1f),
                            verticalArrangement = Arrangement.spacedBy(MaaDesignTokens.Spacing.xxs),
                        ) {
                            Text(
                                text = "${prep.neighbor.names.resolve(state.languageTag)} · ${prep.outfit.item.name}",
                                style = MaterialTheme.typography.titleSmall,
                                fontWeight = FontWeight.SemiBold,
                            )
                            Text(
                                text = stringResource(R.string.neighbor_hb_plan_later_tag_fmt, prep.outfit.gift),
                                style = MaterialTheme.typography.labelSmall,
                                color = MaterialTheme.colorScheme.onSurfaceVariant,
                            )
                        }
                        FilterChip(
                            selected = prep.outfit.owned,
                            onClick = { vm.toggleOwnedClothing(prep.outfit.item.id) },
                            label = {
                                Text(
                                    stringResource(
                                        if (prep.outfit.owned) {
                                            R.string.neighbor_hb_wardrobe_owned
                                        } else {
                                            R.string.neighbor_hb_wardrobe_unowned
                                        },
                                    ),
                                )
                            },
                        )
                    }
                }
            }
        }
    }
}

@OptIn(ExperimentalLayoutApi::class)
@Composable
private fun WaitingGiftPlanCard(
    row: PlannedNeighborGiftRow,
    languageTag: String,
    vm: NeighborHandbookViewModel,
) {
    val neighbor = row.neighbor
    val choice = row.choice

    MaaCard {
        Row(
            modifier = Modifier
                .fillMaxWidth()
                .clickable { vm.inspectNeighbor(neighbor.id) },
            horizontalArrangement = Arrangement.spacedBy(MaaDesignTokens.Spacing.sm),
            verticalAlignment = Alignment.CenterVertically,
        ) {
            HandbookItemIcon(
                itemName = neighbor.names.zhCn,
                size = 40.dp,
                modifier = Modifier.clip(CircleShape),
                fallback = {
                    Icon(Icons.Outlined.Groups, contentDescription = null, modifier = Modifier.size(24.dp))
                },
            )
            Column(modifier = Modifier.weight(1f)) {
                Text(
                    text = neighbor.names.resolve(languageTag),
                    style = MaterialTheme.typography.titleMedium,
                    fontWeight = FontWeight.Bold,
                )
                Text(
                    text = row.foundCount?.let {
                        stringResource(R.string.neighbor_hb_found_progress_fmt, it.found, it.total)
                    } ?: stringResource(R.string.neighbor_hb_found_unrecorded),
                    style = MaterialTheme.typography.labelSmall,
                    color = MaterialTheme.colorScheme.onSurfaceVariant,
                )
            }
        }

        // 未解锁「不喜欢」的背包试探候选（退回不耗次数）
        for (test in row.dislikeTests) {
            Surface(
                shape = RoundedCornerShape(MaaTheme.style.radii.inner),
                color = MaterialTheme.colorScheme.surfaceVariant,
                modifier = Modifier.fillMaxWidth(),
            ) {
                Row(
                    modifier = Modifier
                        .fillMaxWidth()
                        .padding(horizontal = MaaDesignTokens.Spacing.sm, vertical = MaaDesignTokens.Spacing.xs),
                    horizontalArrangement = Arrangement.SpaceBetween,
                    verticalAlignment = Alignment.CenterVertically,
                ) {
                    Column(modifier = Modifier.weight(1f)) {
                        Text(
                            text = test.item,
                            style = MaterialTheme.typography.bodyMedium,
                            fontWeight = FontWeight.SemiBold,
                        )
                        Text(
                            text = stringResource(R.string.neighbor_hb_plan_dislike_test_fmt, test.name),
                            style = MaterialTheme.typography.labelSmall,
                            color = MaterialTheme.colorScheme.onSurfaceVariant,
                        )
                    }
                    TextButton(
                        onClick = {
                            vm.markPreferenceFound(neighbor.id, GiftReaction.DISLIKE, test.key, test.name)
                        },
                    ) {
                        Text(stringResource(R.string.neighbor_hb_plan_btn_tried))
                    }
                }
            }
        }

        HorizontalDivider()

        if (choice == null) {
            Text(
                text = stringResource(R.string.neighbor_hb_plan_no_gift),
                style = MaterialTheme.typography.bodyMedium,
                color = MaterialTheme.colorScheme.onSurfaceVariant,
            )
        } else {
            Row(
                modifier = Modifier.fillMaxWidth(),
                horizontalArrangement = Arrangement.spacedBy(MaaDesignTokens.Spacing.sm),
                verticalAlignment = Alignment.CenterVertically,
            ) {
                HandbookItemIcon(
                    itemName = choice.name,
                    size = 42.dp,
                    fallback = {
                        Icon(
                            imageVector = Icons.Outlined.CardGiftcard,
                            contentDescription = null,
                            tint = MaterialTheme.colorScheme.primary,
                            modifier = Modifier.size(26.dp),
                        )
                    },
                )
                Column(
                    modifier = Modifier.weight(1f),
                    verticalArrangement = Arrangement.spacedBy(MaaDesignTokens.Spacing.xxs),
                ) {
                    Text(
                        text = choice.name,
                        style = MaterialTheme.typography.titleSmall,
                        fontWeight = FontWeight.Bold,
                    )
                    val reasonText = when {
                        choice.fresh && choice.doubtful ->
                            stringResource(R.string.neighbor_hb_plan_reason_maybe_new_fmt, choice.match.name)
                        choice.fresh ->
                            stringResource(R.string.neighbor_hb_plan_reason_new_fmt, choice.match.name)
                        else ->
                            "${stringResource(reactionLabelRes(choice.match.reaction))} · ${choice.match.name}"
                    }
                    Text(
                        text = reasonText,
                        style = MaterialTheme.typography.bodySmall,
                        color = if (choice.fresh) MaterialTheme.colorScheme.primary else MaterialTheme.colorScheme.onSurfaceVariant,
                    )
                    FlowRow(
                        horizontalArrangement = Arrangement.spacedBy(MaaDesignTokens.Spacing.xs),
                        verticalArrangement = Arrangement.spacedBy(MaaDesignTokens.Spacing.xs),
                    ) {
                        NeighborSmallPill(stringResource(giftSourceLabelRes(choice.source)))
                        NeighborSmallPill(
                            text = choice.cost?.let {
                                stringResource(R.string.neighbor_hb_plan_cost_fmt, it.roundToInt())
                            } ?: stringResource(R.string.neighbor_hb_plan_cost_unknown),
                        )
                        // PR #1904 双标签实测归因徽章
                        row.observedCredit?.let { obs ->
                            MaaToneBadge(
                                text = stringResource(
                                    R.string.neighbor_hb_plan_observed_badge_fmt,
                                    obs.credited,
                                    obs.other,
                                ),
                                tone = MaaTheme.palette.info,
                                icon = Icons.Outlined.AutoAwesome,
                            )
                        }
                    }
                }
            }
        }

        FlowRow(
            horizontalArrangement = Arrangement.spacedBy(MaaDesignTokens.Spacing.xs),
            verticalArrangement = Arrangement.spacedBy(MaaDesignTokens.Spacing.xs),
        ) {
            if (choice != null) {
                MaaOutlinedButton(
                    onClick = { vm.markGiftSent(neighbor.id, choice) },
                    contentPadding = PaddingValues(horizontal = 10.dp, vertical = 6.dp),
                ) {
                    Icon(Icons.Outlined.Check, contentDescription = null, modifier = Modifier.size(14.dp))
                    Spacer(modifier = Modifier.width(4.dp))
                    Text(stringResource(R.string.neighbor_hb_plan_btn_give), style = MaterialTheme.typography.labelSmall)
                }
                MaaOutlinedButton(
                    onClick = { vm.skipGiftToday(neighbor.id, choice.name) },
                    contentPadding = PaddingValues(horizontal = 10.dp, vertical = 6.dp),
                ) {
                    Icon(Icons.Outlined.Refresh, contentDescription = null, modifier = Modifier.size(14.dp))
                    Spacer(modifier = Modifier.width(4.dp))
                    Text(stringResource(R.string.neighbor_hb_plan_btn_another), style = MaterialTheme.typography.labelSmall)
                }
                if (choice.fresh) {
                    TextButton(
                        onClick = {
                            vm.markPreferenceFound(
                                neighborId = neighbor.id,
                                reaction = choice.match.reaction,
                                key = choice.match.key,
                                displayGiftName = choice.match.name,
                            )
                        },
                    ) {
                        Text(stringResource(R.string.neighbor_hb_plan_btn_already_found))
                    }
                }
            }
            TextButton(onClick = { vm.markGiftSent(neighbor.id, null) }) {
                Text(stringResource(R.string.neighbor_hb_plan_btn_sent))
            }
        }
    }
}

@OptIn(ExperimentalLayoutApi::class)
@Composable
private fun NeighborDetailDialog(
    neighbor: NeighborProfileData,
    state: NeighborHandbookUiState,
    vm: NeighborHandbookViewModel,
    onDismiss: () -> Unit,
    onJumpToStarsea: ((String) -> Unit)?,
    onJumpToRecipe: ((String) -> Unit)?,
) {
    var innerTab by rememberSaveable(neighbor.id) { mutableIntStateOf(0) }
    val isMet = neighbor.id in state.effectiveMetIds
    val isSettled = isMet && state.directoryState.isSettled(neighbor.id)
    val foundMap = state.foundByNeighbor[neighbor.id]

    AlertDialog(
        onDismissRequest = onDismiss,
        title = {
            Row(
                horizontalArrangement = Arrangement.spacedBy(MaaDesignTokens.Spacing.sm),
                verticalAlignment = Alignment.CenterVertically,
            ) {
                HandbookItemIcon(
                    itemName = neighbor.names.zhCn,
                    size = 40.dp,
                    modifier = Modifier.clip(CircleShape),
                    fallback = { Icon(Icons.Outlined.Groups, contentDescription = null) },
                )
                Column(modifier = Modifier.weight(1f)) {
                    Text(
                        text = neighbor.names.resolve(state.languageTag),
                        style = MaterialTheme.typography.titleLarge,
                        fontWeight = FontWeight.Bold,
                    )
                    if (neighbor.nickname.isNotBlank()) {
                        Text(
                            text = neighbor.nickname,
                            style = MaterialTheme.typography.bodySmall,
                            color = MaterialTheme.colorScheme.onSurfaceVariant,
                        )
                    }
                }
            }
        },
        text = {
            Column(
                modifier = Modifier
                    .fillMaxWidth()
                    .verticalScroll(rememberScrollState()),
                verticalArrangement = Arrangement.spacedBy(MaaDesignTokens.Spacing.sm),
            ) {
                FlowRow(
                    horizontalArrangement = Arrangement.spacedBy(MaaDesignTokens.Spacing.xs),
                    verticalArrangement = Arrangement.spacedBy(MaaDesignTokens.Spacing.xs),
                ) {
                    FilterChip(
                        selected = isMet,
                        onClick = { vm.toggleMet(neighbor.id) },
                        label = {
                            Text(
                                stringResource(
                                    if (isMet) R.string.neighbor_hb_badge_met else R.string.neighbor_hb_badge_unmet,
                                ),
                            )
                        },
                    )
                    FilterChip(
                        selected = isSettled,
                        onClick = { vm.setSettled(neighbor.id, !isSettled) },
                        label = {
                            Text(
                                stringResource(
                                    if (isSettled) R.string.neighbor_hb_badge_settled else R.string.neighbor_hb_badge_away,
                                ),
                            )
                        },
                    )
                    neighbor.bodySize?.let { sz ->
                        NeighborSmallPill(stringResource(R.string.neighbor_hb_size_badge_fmt, sz.letter))
                    }
                }

                neighbor.schedule?.let { sch ->
                    if (sch.out.isNotBlank() || sch.home.isNotBlank()) {
                        Text(
                            text = stringResource(R.string.neighbor_hb_schedule_fmt, sch.out, sch.home),
                            style = MaterialTheme.typography.labelSmall,
                            color = MaterialTheme.colorScheme.onSurfaceVariant,
                        )
                    }
                }
                neighbor.recipe?.let { rec ->
                    Row(
                        modifier = Modifier.fillMaxWidth(),
                        horizontalArrangement = Arrangement.SpaceBetween,
                        verticalAlignment = Alignment.CenterVertically,
                    ) {
                        Text(
                            text = stringResource(
                                R.string.neighbor_hb_detail_recipe_fmt,
                                rec.names.resolve(state.languageTag),
                            ),
                            style = MaterialTheme.typography.bodySmall,
                            modifier = Modifier.weight(1f),
                        )
                        if (onJumpToRecipe != null && rec.id.isNotBlank()) {
                            TextButton(
                                onClick = {
                                    onDismiss()
                                    onJumpToRecipe(rec.id)
                                },
                            ) {
                                Text(stringResource(R.string.checklist_nav_jump_action))
                            }
                        }
                    }
                }
                neighbor.bestieOutfit?.let { bff ->
                    Text(
                        text = stringResource(
                            R.string.neighbor_hb_detail_bestie_fmt,
                            bff.names.resolve(state.languageTag),
                        ),
                        style = MaterialTheme.typography.bodySmall,
                    )
                }
                if (neighbor.encounterIsletIds.isNotEmpty()) {
                    FlowRow(
                        horizontalArrangement = Arrangement.spacedBy(MaaDesignTokens.Spacing.xs),
                        verticalArrangement = Arrangement.spacedBy(MaaDesignTokens.Spacing.xs),
                    ) {
                        Text(
                            text = stringResource(R.string.neighbor_hb_detail_encounter_islet),
                            style = MaterialTheme.typography.labelSmall,
                            color = MaterialTheme.colorScheme.onSurfaceVariant,
                        )
                        for (isletId in neighbor.encounterIsletIds) {
                            if (onJumpToStarsea != null) {
                                FilterChip(
                                    selected = false,
                                    onClick = {
                                        onDismiss()
                                        onJumpToStarsea(isletId)
                                    },
                                    label = { Text(isletId) },
                                )
                            } else {
                                NeighborSmallPill(isletId)
                            }
                        }
                    }
                }

                Row(horizontalArrangement = Arrangement.spacedBy(MaaDesignTokens.Spacing.xs)) {
                    FilterChip(
                        selected = innerTab == 0,
                        onClick = { innerTab = 0 },
                        label = { Text(stringResource(R.string.neighbor_hb_detail_tab_prefs)) },
                    )
                    FilterChip(
                        selected = innerTab == 1,
                        onClick = { innerTab = 1 },
                        leadingIcon = {
                            Icon(Icons.Outlined.Checkroom, contentDescription = null, modifier = Modifier.size(16.dp))
                        },
                        label = { Text("${stringResource(R.string.neighbor_hb_detail_tab_wardrobe)} (${state.inspectedWardrobe.size})") },
                    )
                }

                HorizontalDivider()

                if (innerTab == 0) {
                    Text(
                        text = stringResource(R.string.neighbor_hb_pref_cycle_hint),
                        style = MaterialTheme.typography.labelSmall,
                        color = MaterialTheme.colorScheme.onSurfaceVariant,
                    )
                    for (reaction in GiftReaction.entries) {
                        val entries = neighbor.gifts.entriesFor(reaction)
                        if (entries.isEmpty()) continue
                        Text(
                            text = "${stringResource(reactionLabelRes(reaction))} (${entries.size})",
                            style = MaterialTheme.typography.titleSmall,
                            fontWeight = FontWeight.SemiBold,
                        )
                        for (gift in entries) {
                            val st = foundState(foundMap, reaction, gift)
                            PreferenceEntryRow(
                                gift = gift,
                                state = st,
                                onCycleState = { vm.cyclePreferenceFound(neighbor.id, reaction, gift) },
                                onInspect = { vm.openPreferenceSheet(neighbor.id, reaction, gift) },
                            )
                        }
                    }
                } else {
                    neighbor.bodySize?.let { sz ->
                        Text(
                            text = stringResource(R.string.neighbor_hb_wardrobe_size_note_fmt, sz.letter),
                            style = MaterialTheme.typography.labelSmall,
                            color = MaterialTheme.colorScheme.onSurfaceVariant,
                        )
                    }
                    OutlinedTextField(
                        value = state.wardrobeQuery,
                        onValueChange = vm::updateWardrobeQuery,
                        placeholder = { Text(stringResource(R.string.neighbor_hb_wardrobe_search_hint)) },
                        singleLine = true,
                        modifier = Modifier.fillMaxWidth(),
                    )
                    for (entry in state.inspectedWardrobe.take(40)) {
                        WardrobeClothingRow(
                            entry = entry,
                            onToggleOwned = { vm.toggleOwnedClothing(entry.item.id) },
                        )
                    }
                }
            }
        },
        confirmButton = {
            TextButton(onClick = onDismiss) {
                Text(stringResource(R.string.starsea_detail_close))
            }
        },
    )
}

@Composable
private fun PreferenceEntryRow(
    gift: NeighborGiftEntry,
    state: FoundState,
    onCycleState: () -> Unit,
    onInspect: () -> Unit,
) {
    val label = if (gift.isTag) "#${gift.cleanTagName}" else gift.name
    val stateTone = when (state) {
        FoundState.FOUND -> MaaTheme.palette.success
        FoundState.LOCKED -> MaaTheme.palette.warning
        FoundState.UNKNOWN -> MaaTheme.palette.info
    }
    Row(
        modifier = Modifier
            .fillMaxWidth()
            .clickable(onClick = onInspect)
            .padding(vertical = MaaDesignTokens.Spacing.xxs),
        horizontalArrangement = Arrangement.SpaceBetween,
        verticalAlignment = Alignment.CenterVertically,
    ) {
        Text(
            text = label,
            style = MaterialTheme.typography.bodyMedium,
            fontWeight = FontWeight.Medium,
            maxLines = 1,
            overflow = TextOverflow.Ellipsis,
            modifier = Modifier.weight(1f),
        )
        Spacer(modifier = Modifier.width(MaaDesignTokens.Spacing.xs))
        MaaToneBadge(
            text = stringResource(foundStateLabelRes(state)),
            tone = stateTone,
            modifier = Modifier.clickable(onClick = onCycleState),
        )
    }
}

@OptIn(ExperimentalLayoutApi::class)
@Composable
private fun WardrobeClothingRow(
    entry: NeighborWardrobeClothingItem,
    onToggleOwned: () -> Unit,
) {
    Surface(
        shape = RoundedCornerShape(MaaTheme.style.radii.inner),
        color = MaterialTheme.colorScheme.surfaceVariant,
        modifier = Modifier.fillMaxWidth(),
    ) {
        Row(
            modifier = Modifier
                .fillMaxWidth()
                .padding(horizontal = MaaDesignTokens.Spacing.sm, vertical = MaaDesignTokens.Spacing.xs),
            horizontalArrangement = Arrangement.SpaceBetween,
            verticalAlignment = Alignment.CenterVertically,
        ) {
            Column(
                modifier = Modifier.weight(1f),
                verticalArrangement = Arrangement.spacedBy(MaaDesignTokens.Spacing.xxs),
            ) {
                Text(
                    text = entry.item.name,
                    style = MaterialTheme.typography.bodySmall,
                    fontWeight = FontWeight.SemiBold,
                )
                FlowRow(
                    horizontalArrangement = Arrangement.spacedBy(MaaDesignTokens.Spacing.xxs),
                    verticalArrangement = Arrangement.spacedBy(MaaDesignTokens.Spacing.xxs),
                ) {
                    NeighborSmallPill(entry.kindName)
                    entry.item.neighborPrice?.let { price ->
                        NeighborSmallPill(stringResource(R.string.neighbor_hb_wardrobe_price_fmt, price))
                    }
                    for (r in entry.reactions) {
                        MaaToneBadge(
                            text = stringResource(reactionLabelRes(r)),
                            tone = when (r) {
                                GiftReaction.LOVE -> MaaTheme.palette.warning
                                GiftReaction.LIKE -> MaaTheme.palette.success
                                GiftReaction.DISLIKE -> MaaTone(
                                    container = MaterialTheme.colorScheme.errorContainer,
                                    content = MaterialTheme.colorScheme.onErrorContainer,
                                )
                            },
                        )
                    }
                }
            }
            FilterChip(
                selected = entry.owned,
                onClick = onToggleOwned,
                label = {
                    Text(
                        text = stringResource(
                            if (entry.owned) R.string.neighbor_hb_wardrobe_owned else R.string.neighbor_hb_wardrobe_unowned,
                        ),
                        style = MaterialTheme.typography.labelSmall,
                    )
                },
            )
        }
    }
}

@OptIn(ExperimentalLayoutApi::class)
@Composable
private fun PreferenceDetailDialog(
    sheet: InspectedPreferenceSheet,
    onDismiss: () -> Unit,
) {
    val titleText = if (sheet.gift.isTag) "#${sheet.gift.cleanTagName}" else sheet.gift.name
    AlertDialog(
        onDismissRequest = onDismiss,
        title = { Text(titleText, fontWeight = FontWeight.Bold) },
        text = {
            Column(
                modifier = Modifier
                    .fillMaxWidth()
                    .verticalScroll(rememberScrollState()),
                verticalArrangement = Arrangement.spacedBy(MaaDesignTokens.Spacing.xs),
            ) {
                for (item in sheet.orderedItems.take(50)) {
                    Surface(
                        shape = RoundedCornerShape(MaaTheme.style.radii.inner),
                        color = MaterialTheme.colorScheme.surfaceVariant,
                        modifier = Modifier.fillMaxWidth(),
                    ) {
                        Column(
                            modifier = Modifier.padding(horizontal = MaaDesignTokens.Spacing.sm, vertical = MaaDesignTokens.Spacing.xs),
                            verticalArrangement = Arrangement.spacedBy(MaaDesignTokens.Spacing.xxs),
                        ) {
                            Row(
                                modifier = Modifier.fillMaxWidth(),
                                horizontalArrangement = Arrangement.SpaceBetween,
                                verticalAlignment = Alignment.CenterVertically,
                            ) {
                                Text(
                                    text = item.name,
                                    style = MaterialTheme.typography.bodySmall,
                                    fontWeight = FontWeight.SemiBold,
                                    modifier = Modifier.weight(1f),
                                )
                                item.price?.let { p ->
                                    Text(
                                        text = stringResource(R.string.neighbor_hb_plan_cost_fmt, p.roundToInt()),
                                        style = MaterialTheme.typography.labelSmall,
                                        color = MaterialTheme.colorScheme.onSurfaceVariant,
                                    )
                                }
                            }
                            item.hint?.let { hint ->
                                val (text, tone) = when (hint) {
                                    is GiftUnlockHint.Clear ->
                                        stringResource(R.string.neighbor_hb_hint_clear) to MaaTheme.palette.success
                                    is GiftUnlockHint.Inferred ->
                                        stringResource(R.string.neighbor_hb_hint_inferred) to MaaTheme.palette.info
                                    is GiftUnlockHint.Possible -> when (hint.observed) {
                                        ObservedCreditOutcome.HIT ->
                                            stringResource(R.string.neighbor_hb_hint_possible_hit_fmt, hint.by) to MaaTheme.palette.success
                                        ObservedCreditOutcome.MISS ->
                                            stringResource(R.string.neighbor_hb_hint_possible_miss_fmt, hint.by) to MaaTone(
                                                container = MaterialTheme.colorScheme.errorContainer,
                                                content = MaterialTheme.colorScheme.onErrorContainer,
                                            )
                                        null ->
                                            stringResource(R.string.neighbor_hb_hint_possible_ambiguous_fmt, hint.by) to MaaTheme.palette.warning
                                    }
                                    is GiftUnlockHint.Blocked -> when (hint.reaction) {
                                        GiftReaction.DISLIKE ->
                                            stringResource(R.string.neighbor_hb_hint_blocked_dislike_fmt, hint.byTagOrItem) to MaaTone(
                                                container = MaterialTheme.colorScheme.errorContainer,
                                                content = MaterialTheme.colorScheme.onErrorContainer,
                                            )
                                        else ->
                                            stringResource(R.string.neighbor_hb_hint_blocked_love_fmt, hint.byTagOrItem) to MaaTheme.palette.warning
                                    }
                                }
                                MaaToneBadge(text = text, tone = tone)
                            }
                        }
                    }
                }

                if (sheet.unsureFurniture.isNotEmpty()) {
                    HorizontalDivider()
                    Text(
                        text = stringResource(R.string.neighbor_hb_unsure_furniture_fmt, sheet.unsureFurniture.size),
                        style = MaterialTheme.typography.labelMedium,
                        fontWeight = FontWeight.SemiBold,
                    )
                    FlowRow(
                        horizontalArrangement = Arrangement.spacedBy(MaaDesignTokens.Spacing.xs),
                        verticalArrangement = Arrangement.spacedBy(MaaDesignTokens.Spacing.xs),
                    ) {
                        for (name in sheet.unsureFurniture.take(20)) {
                            NeighborSmallPill(name)
                        }
                    }
                }

                if (sheet.refusedFurniture.isNotEmpty()) {
                    HorizontalDivider()
                    Text(
                        text = stringResource(R.string.neighbor_hb_refused_furniture_fmt, sheet.refusedFurniture.size),
                        style = MaterialTheme.typography.labelMedium,
                        fontWeight = FontWeight.SemiBold,
                        color = MaterialTheme.colorScheme.error,
                    )
                    FlowRow(
                        horizontalArrangement = Arrangement.spacedBy(MaaDesignTokens.Spacing.xs),
                        verticalArrangement = Arrangement.spacedBy(MaaDesignTokens.Spacing.xs),
                    ) {
                        for (name in sheet.refusedFurniture.take(20)) {
                            NeighborSmallPill(name)
                        }
                    }
                }
            }
        },
        confirmButton = {
            TextButton(onClick = onDismiss) {
                Text(stringResource(R.string.starsea_detail_close))
            }
        },
    )
}

@Composable
private fun NeighborSmallPill(text: String) {
    Surface(
        shape = RoundedCornerShape(MaaTheme.style.radii.inner),
        color = MaterialTheme.colorScheme.surfaceVariant,
    ) {
        Text(
            text = text,
            style = MaterialTheme.typography.labelSmall,
            color = MaterialTheme.colorScheme.onSurfaceVariant,
            maxLines = 1,
            overflow = TextOverflow.Ellipsis,
            modifier = Modifier.padding(horizontal = 8.dp, vertical = 3.dp),
        )
    }
}

@Composable
private fun rememberNeighborLanguageTag(): String {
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

@StringRes
private fun neighborTabLabelRes(tab: NeighborHandbookTab): Int = when (tab) {
    NeighborHandbookTab.BROWSE -> R.string.neighbor_hb_tab_browse
    NeighborHandbookTab.GIFT_PLAN -> R.string.neighbor_hb_tab_gifts
}

@StringRes
private fun reactionLabelRes(reaction: GiftReaction): Int = when (reaction) {
    GiftReaction.LOVE -> R.string.neighbor_hb_reaction_love
    GiftReaction.LIKE -> R.string.neighbor_hb_reaction_like
    GiftReaction.DISLIKE -> R.string.neighbor_hb_reaction_dislike
}

@StringRes
private fun foundStateLabelRes(state: FoundState): Int = when (state) {
    FoundState.FOUND -> R.string.neighbor_hb_state_found
    FoundState.LOCKED -> R.string.neighbor_hb_state_locked
    FoundState.UNKNOWN -> R.string.neighbor_hb_state_unknown
}

@StringRes
private fun giftSourceLabelRes(source: GiftSource): Int = when (source) {
    GiftSource.BAG -> R.string.neighbor_hb_plan_source_bag
    GiftSource.COOK -> R.string.neighbor_hb_plan_source_cook
    GiftSource.CRAFT -> R.string.neighbor_hb_plan_source_craft
    GiftSource.SHOP -> R.string.neighbor_hb_plan_source_shop
}
