package com.aliothmoon.maafw.ui.starsea

import com.aliothmoon.maafw.ui.components.PetitHelpButton
import android.content.Context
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
import androidx.compose.material.icons.outlined.Clear
import androidx.compose.material.icons.outlined.ExpandLess
import androidx.compose.material.icons.outlined.ExpandMore
import androidx.compose.material.icons.outlined.Explore
import androidx.compose.material.icons.outlined.Info
import androidx.compose.material.icons.outlined.Search
import androidx.compose.material.icons.outlined.WarningAmber
import androidx.compose.material3.AlertDialog
import androidx.compose.material3.CircularProgressIndicator
import androidx.compose.material3.ExperimentalMaterial3Api
import androidx.compose.material3.FilterChip
import androidx.compose.material3.HorizontalDivider
import androidx.compose.material3.Icon
import androidx.compose.material3.IconButton
import androidx.compose.material3.InputChip
import androidx.compose.material3.MaterialTheme
import androidx.compose.material3.OutlinedTextField
import androidx.compose.material3.PrimaryScrollableTabRow
import androidx.compose.material3.Scaffold
import androidx.compose.material3.Surface
import androidx.compose.material3.Tab
import androidx.compose.material3.Text
import androidx.compose.material3.TextButton
import androidx.compose.material3.TopAppBar
import androidx.compose.runtime.Composable
import androidx.compose.runtime.LaunchedEffect
import androidx.compose.runtime.getValue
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
import com.aliothmoon.maafw.R
import com.aliothmoon.maafw.living.DreamcrownGuideNote
import com.aliothmoon.maafw.living.DreamcrownNoteCategory
import com.aliothmoon.maafw.living.StarAnchorComboGroup
import com.aliothmoon.maafw.living.StarAnchorIsletRecommendation
import com.aliothmoon.maafw.living.StarAnchorPlanner
import com.aliothmoon.maafw.living.StarAnchorTarget
import com.aliothmoon.maafw.living.StarAnchorTargetCategory
import com.aliothmoon.maafw.living.StarseaCatalog
import com.aliothmoon.maafw.living.StarseaIslet
import com.aliothmoon.maafw.living.StarseaProgressStore
import com.aliothmoon.maafw.stats.AccountScopedStatsBus
import com.aliothmoon.maafw.stats.AlbumProgressBus
import com.aliothmoon.maafw.stats.HarvestCatalog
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
import java.util.Locale
import kotlinx.coroutines.withContext
import timber.log.Timber

/** 星海工作台独立路由常量（便于协调者无冲突挂接导航）。 */
object StarseaRoutes {
    const val STARSEA_WORKBENCH = "starsea_workbench"
}

private const val STARSEA_ASSET_PATH = "data/starsea.json"
private const val MAX_VISIBLE_PLANNER_CHIPS = 48

private object StarseaAssetCache {
    @Volatile
    private var cachedStarsea: StarseaCatalog? = null

    @Volatile
    private var cachedHarvest: HarvestCatalog? = null

    fun loadStarsea(context: Context): StarseaCatalog {
        cachedStarsea?.let { return it }
        synchronized(this) {
            cachedStarsea?.let { return it }
            val raw = context.applicationContext.assets.open(STARSEA_ASSET_PATH)
                .bufferedReader(Charsets.UTF_8)
                .use { it.readText() }
            return StarseaCatalog.parse(raw).also { cachedStarsea = it }
        }
    }

    fun loadHarvest(context: Context): HarvestCatalog? {
        val busCatalog = AlbumProgressBus.catalog()
        if (busCatalog.species.isNotEmpty()) return busCatalog
        cachedHarvest?.let { return it }
        synchronized(this) {
            cachedHarvest?.let { return it }
            return runCatching {
                HarvestCatalog.fromAssets(context.applicationContext)
            }.onFailure {
                Timber.w(it, "Failed to load harvest catalog for StarseaWorkbench")
            }.getOrNull()?.also { cachedHarvest = it }
        }
    }
}

/**
 * 星海图鉴、丰饶宝箱 32 张创想卡检索、星锚规划（#1874）与梦冠攻略统一工作台页面。
 */
@OptIn(ExperimentalMaterial3Api::class)
@Composable
fun StarseaWorkbenchScreen(
    onBack: () -> Unit,
    modifier: Modifier = Modifier,
    initialTab: StarseaTab = StarseaTab.ISLETS,
    initialIsletId: String? = null,
    progressStore: StarseaProgressStore? = null,
    textMatcher: (candidate: String, query: String) -> Boolean = StarAnchorPlanner::defaultTextMatcher,
    onJumpToNeighbor: ((neighborId: String) -> Unit)? = null,
) {
    val context = LocalContext.current
    val languageTag = rememberStarseaLanguageTag()
    val registryState by AccountScopedStatsBus.registryState.collectAsStateWithLifecycle()
    val albumState by AlbumProgressBus.state.collectAsStateWithLifecycle()
    val activeAccountId = registryState.activeAccountKey.ifBlank { "default" }

    val resolvedStore = remember(progressStore, context) {
        progressStore ?: StarseaProgressStore(context.applicationContext)
    }
    val vm: StarseaWorkbenchViewModel = viewModel(
        factory = remember(resolvedStore, textMatcher, initialTab, initialIsletId) {
            object : ViewModelProvider.Factory {
                @Suppress("UNCHECKED_CAST")
                override fun <T : ViewModel> create(modelClass: Class<T>): T =
                    StarseaWorkbenchViewModel(
                        progressStore = resolvedStore,
                        textMatcher = textMatcher,
                        initialTab = initialTab,
                        initialIsletId = initialIsletId,
                    ) as T
            }
        },
    )

    val uiState by vm.uiState.collectAsStateWithLifecycle()
    var progressSheetOpen by remember { mutableStateOf(false) }

    LaunchedEffect(context, vm) {
        if (uiState.catalog == null) {
            val (starsea, harvest) = withContext(MaaDispatchers.IO) {
                StarseaAssetCache.loadStarsea(context) to StarseaAssetCache.loadHarvest(context)
            }
            vm.setCatalogs(
                starsea = starsea,
                harvest = harvest,
                accountId = activeAccountId,
                languageTag = languageTag,
                collectedCreatureIds = albumState.collectedIds,
            )
        }
    }

    LaunchedEffect(activeAccountId, languageTag, albumState.collectedIds, uiState.catalog) {
        if (uiState.catalog != null) {
            vm.syncContext(
                accountId = activeAccountId,
                languageTag = languageTag,
                collectedCreatureIds = albumState.collectedIds,
            )
        }
    }

    LaunchedEffect(uiState.storageErrorMessage) {
        val err = uiState.storageErrorMessage ?: return@LaunchedEffect
        Toast.makeText(context, err, Toast.LENGTH_SHORT).show()
        vm.clearStorageError()
    }

    Scaffold(
        modifier = modifier.fillMaxSize(),
        containerColor = MaterialTheme.colorScheme.background,
        topBar = {
            TopAppBar(
                title = {
                    Row(
                        verticalAlignment = Alignment.CenterVertically,
                        horizontalArrangement = Arrangement.spacedBy(8.dp),
                    ) {
                        Text(stringResource(R.string.starsea_title), maxLines = 1, overflow = TextOverflow.Ellipsis)
                        HandbookProgressPill(
                            label = stringResource(R.string.hb_exp_progress_pill_visited),
                            collected = if (!uiState.isLoading) uiState.visitedCount else null,
                            total = uiState.totalIsletCount,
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
                    PetitHelpButton(workbenchId = "starsea")
                },
            )
        },
    ) { innerPadding ->
        Column(
            modifier = Modifier
                .fillMaxSize()
                .padding(innerPadding),
        ) {
            PrimaryScrollableTabRow(
                selectedTabIndex = uiState.activeTab.ordinal,
                edgePadding = MaaTheme.style.layout.pageHorizontalPadding,
            ) {
                for (tab in StarseaTab.entries) {
                    Tab(
                        selected = uiState.activeTab == tab,
                        onClick = { vm.selectTab(tab) },
                        text = { Text(stringResource(starseaTabLabelRes(tab))) },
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
                    StarseaTab.ISLETS -> StarseaIsletsTab(
                        state = uiState,
                        vm = vm,
                    )
                    StarseaTab.CHESTS -> StarseaChestsTab(
                        state = uiState,
                        vm = vm,
                    )
                    StarseaTab.PLANNER -> StarAnchorPlannerTab(
                        state = uiState,
                        vm = vm,
                    )
                    StarseaTab.DREAMCROWN -> DreamcrownGuideTab(
                        state = uiState,
                        vm = vm,
                    )
                }
            }
        }
    }

    // 页头进度明细弹窗 (#1903)：按星区与偶遇、按星屿类型与高阶星屿全选/清空与原位撤销
    if (progressSheetOpen && !uiState.isLoading) {
        val catalog = uiState.catalog
        if (catalog != null) {
            val allIsletIds = remember(catalog) { catalog.islets.map { it.id } }
            val regionGroups = buildList {
                for (region in catalog.regions) {
                    val ids = catalog.islets.filter { it.region == region.id }.map { it.id }
                    if (ids.isNotEmpty()) {
                        add(
                            HandbookProgressGroup(
                                id = region.id,
                                sectionKey = "region",
                                title = regionLocalizedName(region.names, uiState.languageTag, region.id),
                                itemIds = ids,
                            ),
                        )
                    }
                }
                val encounterIds = catalog.islets.filter { it.region.isNullOrBlank() }.map { it.id }
                if (encounterIds.isNotEmpty()) {
                    add(
                        HandbookProgressGroup(
                            id = StarseaCatalog.ENCOUNTER_REGION_ID,
                            sectionKey = "region",
                            title = stringResource(R.string.starsea_region_encounter),
                            itemIds = encounterIds,
                        ),
                    )
                }
            }
            val typeGroups = buildList {
                val distinctTypes = catalog.islets.map { it.type }.distinct()
                for (t in distinctTypes) {
                    val ids = catalog.islets.filter { it.type == t }.map { it.id }
                    if (ids.isNotEmpty()) {
                        add(
                            HandbookProgressGroup(
                                id = t,
                                sectionKey = "type",
                                title = stringResource(isletTypeLabelRes(t)),
                                itemIds = ids,
                            ),
                        )
                    }
                }
                val plusIds = catalog.islets.filter { it.plus }.map { it.id }
                if (plusIds.isNotEmpty()) {
                    add(
                        HandbookProgressGroup(
                            id = "__plus__",
                            sectionKey = "type",
                            title = stringResource(R.string.hb_exp_progress_group_starsea_plus),
                            itemIds = plusIds,
                        ),
                    )
                }
            }
            val sections = buildList {
                if (regionGroups.isNotEmpty()) {
                    add(HandbookProgressSection("region", stringResource(R.string.hb_exp_progress_sec_by_region), regionGroups))
                }
                if (typeGroups.isNotEmpty()) {
                    add(HandbookProgressSection("type", stringResource(R.string.hb_exp_progress_sec_by_islet_type), typeGroups))
                }
            }
            HandbookProgressSheet(
                title = stringResource(R.string.hb_exp_progress_sheet_starsea),
                allItemIds = allIsletIds,
                collectedIds = uiState.progress.visitedIsletIds,
                sections = sections,
                undoState = uiState.progressUndoState,
                onApplyBatch = vm::applyVisitedProgressBatch,
                onUndoBatch = vm::undoVisitedProgressBatch,
                onDismiss = { progressSheetOpen = false },
            )
        }
    }

    uiState.inspectedIslet?.let { islet ->
        IsletDetailDialog(
            islet = islet,
            state = uiState,
            vm = vm,
            onDismiss = { vm.inspectIslet(null) },
            onJumpToNeighbor = onJumpToNeighbor,
        )
    }
}

@OptIn(ExperimentalLayoutApi::class)
@Composable
private fun StarseaIsletsTab(
    state: StarseaWorkbenchUiState,
    vm: StarseaWorkbenchViewModel,
) {
    val catalog = state.catalog ?: return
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
        item(key = "islets_summary_controls") {
            MaaCard {
                FlowRow(
                    horizontalArrangement = Arrangement.spacedBy(MaaDesignTokens.Spacing.xs),
                    verticalArrangement = Arrangement.spacedBy(MaaDesignTokens.Spacing.xs),
                ) {
                    MaaToneBadge(
                        text = stringResource(R.string.starsea_progress_visited_fmt, state.visitedCount, state.totalIsletCount),
                        tone = MaaTheme.palette.info,
                    )
                    MaaToneBadge(
                        text = stringResource(R.string.starsea_progress_chests_fmt, state.openedChestCount, state.totalChestCount),
                        tone = MaaTheme.palette.success,
                    )
                    MaaToneBadge(
                        text = stringResource(R.string.starsea_progress_cards_fmt, state.openedCardCount, state.totalCardCount),
                        tone = MaaTheme.palette.warning,
                    )
                }

                OutlinedTextField(
                    value = state.isletQuery,
                    onValueChange = vm::updateIsletQuery,
                    placeholder = { Text(stringResource(R.string.starsea_search_islets_hint)) },
                    leadingIcon = { Icon(Icons.Outlined.Search, contentDescription = null) },
                    trailingIcon = {
                        if (state.isletQuery.isNotEmpty()) {
                            IconButton(onClick = { vm.updateIsletQuery("") }) {
                                Icon(Icons.Outlined.Clear, contentDescription = null)
                            }
                        }
                    },
                    singleLine = true,
                    modifier = Modifier.fillMaxWidth(),
                )

                Row(
                    modifier = Modifier
                        .fillMaxWidth()
                        .horizontalScroll(rememberScrollState()),
                    horizontalArrangement = Arrangement.spacedBy(MaaDesignTokens.Spacing.xs),
                ) {
                    FilterChip(
                        selected = state.selectedRegionId == null,
                        onClick = { vm.selectRegion(null) },
                        label = { Text("${stringResource(R.string.starsea_region_all)} (${catalog.islets.size})") },
                    )
                    for (region in catalog.regions) {
                        val count = catalog.islets.count { it.region == region.id }
                        FilterChip(
                            selected = state.selectedRegionId == region.id,
                            onClick = { vm.selectRegion(region.id) },
                            label = { Text("${regionLocalizedName(region.names, state.languageTag, region.id)} ($count)") },
                        )
                    }
                    val encounterCount = catalog.islets.count { it.region.isNullOrBlank() }
                    FilterChip(
                        selected = state.selectedRegionId == StarseaCatalog.ENCOUNTER_REGION_ID,
                        onClick = { vm.selectRegion(StarseaCatalog.ENCOUNTER_REGION_ID) },
                        label = { Text("${stringResource(R.string.starsea_region_encounter)} ($encounterCount)") },
                    )
                }

                FlowRow(
                    horizontalArrangement = Arrangement.spacedBy(MaaDesignTokens.Spacing.xs),
                    verticalArrangement = Arrangement.spacedBy(MaaDesignTokens.Spacing.xs),
                ) {
                    FilterChip(
                        selected = state.unopenedChestOnly,
                        onClick = vm::toggleUnopenedChestOnly,
                        label = { Text(stringResource(R.string.starsea_filter_unopened_chest)) },
                    )
                    FilterChip(
                        selected = state.hasCardOnly,
                        onClick = vm::toggleHasCardOnly,
                        label = { Text(stringResource(R.string.starsea_filter_has_card)) },
                    )
                    FilterChip(
                        selected = state.unvisitedOnly,
                        onClick = vm::toggleUnvisitedOnly,
                        label = { Text(stringResource(R.string.starsea_filter_unvisited)) },
                    )
                }

                if (state.visibleIslets.isNotEmpty()) {
                    val allVisibleVisited = state.visibleIslets.all { it.id in state.progress.visitedIsletIds }
                    Row(
                        modifier = Modifier.fillMaxWidth(),
                        horizontalArrangement = Arrangement.End,
                    ) {
                        MaaOutlinedButton(
                            onClick = { vm.batchSetVisibleVisited(!allVisibleVisited) },
                            contentPadding = PaddingValues(horizontal = 12.dp, vertical = 6.dp),
                        ) {
                            Text(
                                text = stringResource(
                                    if (allVisibleVisited) R.string.starsea_batch_clear_visited else R.string.starsea_batch_mark_visited,
                                ),
                                style = MaterialTheme.typography.labelMedium,
                            )
                        }
                    }
                }
            }
        }

        if (state.visibleIslets.isEmpty()) {
            item(key = "islets_empty") {
                MaaCard {
                    MaaEmptyState(
                        icon = Icons.Outlined.Explore,
                        title = stringResource(R.string.starsea_empty_islets),
                        hint = "",
                        modifier = Modifier.padding(vertical = MaaDesignTokens.Spacing.lg),
                    )
                }
            }
        } else {
            items(items = state.visibleIslets, key = { "islet_${it.id}" }) { islet ->
                val visited = islet.id in state.progress.visitedIsletIds
                val hasChest = catalog.hasChest(islet.id)
                val chestOpened = hasChest && islet.id in state.progress.openedChestIsletIds
                val chestCard = catalog.getIsletChestCard(islet.id)
                val (caught, totalCreatures) = vm.creatureProgressOf(islet)
                StarseaIsletCard(
                    islet = islet,
                    catalog = catalog,
                    languageTag = state.languageTag,
                    visited = visited,
                    hasChest = hasChest,
                    chestOpened = chestOpened,
                    chestCard = chestCard,
                    caughtCreatures = caught,
                    totalCreatures = totalCreatures,
                    onToggleVisited = { vm.toggleVisited(islet.id) },
                    onToggleChest = { vm.toggleChestOpened(islet.id) },
                    onOpenDetail = { vm.inspectIslet(islet.id) },
                )
            }
        }
    }
}

@OptIn(ExperimentalLayoutApi::class)
@Composable
private fun StarseaIsletCard(
    islet: StarseaIslet,
    catalog: StarseaCatalog,
    languageTag: String,
    visited: Boolean,
    hasChest: Boolean,
    chestOpened: Boolean,
    chestCard: String?,
    caughtCreatures: Int?,
    totalCreatures: Int,
    onToggleVisited: () -> Unit,
    onToggleChest: () -> Unit,
    onOpenDetail: () -> Unit,
) {
    val displayName = islet.displayName(languageTag)
    val firstSpecialtyZh = islet.specialties.firstOrNull()?.itemId?.toString()?.let { id ->
        catalog.items[id]?.get("zh-CN")
    } ?: islet.displayName("zh-CN")
    val markCd = stringResource(R.string.starsea_mark_visited_cd, displayName)

    MaaCard(
        modifier = Modifier.clickable(onClick = onOpenDetail),
    ) {
        Row(
            modifier = Modifier.fillMaxWidth(),
            horizontalArrangement = Arrangement.spacedBy(MaaDesignTokens.Spacing.md),
            verticalAlignment = Alignment.Top,
        ) {
            Surface(
                onClick = onToggleVisited,
                shape = RoundedCornerShape(MaaTheme.style.radii.inner),
                color = if (visited) {
                    MaterialTheme.colorScheme.primaryContainer
                } else {
                    MaterialTheme.colorScheme.surfaceVariant
                },
                border = BorderStroke(
                    width = if (visited) 1.5.dp else 1.dp,
                    color = if (visited) MaterialTheme.colorScheme.primary else MaterialTheme.colorScheme.outline,
                ),
                modifier = Modifier
                    .size(56.dp)
                    .semantics { contentDescription = markCd },
            ) {
                Box(contentAlignment = Alignment.Center) {
                    HandbookItemIcon(
                        itemName = firstSpecialtyZh,
                        size = 44.dp,
                        locked = !visited,
                        fallback = {
                            Icon(
                                imageVector = Icons.Outlined.Explore,
                                contentDescription = null,
                                tint = MaterialTheme.colorScheme.onSurfaceVariant,
                                modifier = Modifier.size(28.dp),
                            )
                        },
                    )
                    if (visited) {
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
                    Text(
                        text = displayName,
                        style = MaterialTheme.typography.titleMedium,
                        fontWeight = FontWeight.Bold,
                        maxLines = 1,
                        overflow = TextOverflow.Ellipsis,
                        modifier = Modifier.weight(1f),
                    )
                    Spacer(modifier = Modifier.width(MaaDesignTokens.Spacing.xs))
                    Text(
                        text = stringResource(if (visited) R.string.starsea_visited_badge else R.string.starsea_unvisited_badge),
                        style = MaterialTheme.typography.labelSmall,
                        fontWeight = FontWeight.SemiBold,
                        color = if (visited) MaterialTheme.colorScheme.primary else MaterialTheme.colorScheme.onSurfaceVariant,
                    )
                }

                FlowRow(
                    horizontalArrangement = Arrangement.spacedBy(MaaDesignTokens.Spacing.xs),
                    verticalArrangement = Arrangement.spacedBy(MaaDesignTokens.Spacing.xs),
                ) {
                    SmallTagPill(text = stringResource(isletTypeLabelRes(islet.type)))
                    val regionLabel = islet.region?.let { rid ->
                        catalog.regionById[rid]?.let { regionLocalizedName(it.names, languageTag, rid) }
                    } ?: stringResource(R.string.starsea_region_encounter)
                    SmallTagPill(text = regionLabel)
                    if (islet.plus) {
                        MaaToneBadge(
                            text = stringResource(R.string.starsea_advanced_islet_badge),
                            tone = MaaTheme.palette.warning,
                        )
                    }
                    if (totalCreatures > 0) {
                        SmallTagPill(
                            text = if (caughtCreatures != null) {
                                stringResource(R.string.starsea_creatures_caught_fmt, caughtCreatures, totalCreatures)
                            } else {
                                stringResource(R.string.starsea_creatures_total_fmt, totalCreatures)
                            },
                        )
                    }
                }

                if (hasChest) {
                    Row(
                        modifier = Modifier.fillMaxWidth(),
                        horizontalArrangement = Arrangement.SpaceBetween,
                        verticalAlignment = Alignment.CenterVertically,
                    ) {
                        Text(
                            text = if (chestCard != null) {
                                stringResource(R.string.starsea_chest_card_fmt, chestCard)
                            } else {
                                stringResource(R.string.starsea_chest_no_card)
                            },
                            style = MaterialTheme.typography.bodySmall,
                            color = if (chestCard != null) {
                                MaterialTheme.colorScheme.onSurface
                            } else {
                                MaterialTheme.colorScheme.onSurfaceVariant
                            },
                            maxLines = 1,
                            overflow = TextOverflow.Ellipsis,
                            modifier = Modifier.weight(1f),
                        )
                        Spacer(modifier = Modifier.width(MaaDesignTokens.Spacing.xs))
                        FilterChip(
                            selected = chestOpened,
                            onClick = onToggleChest,
                            leadingIcon = if (chestOpened) {
                                { Icon(Icons.Outlined.Check, contentDescription = null, modifier = Modifier.size(14.dp)) }
                            } else {
                                null
                            },
                            label = {
                                Text(
                                    text = stringResource(
                                        if (chestOpened) R.string.starsea_chest_opened_badge else R.string.starsea_chest_unopened_badge,
                                    ),
                                    style = MaterialTheme.typography.labelSmall,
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
private fun StarseaChestsTab(
    state: StarseaWorkbenchUiState,
    vm: StarseaWorkbenchViewModel,
) {
    val catalog = state.catalog ?: return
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
        item(key = "chests_controls") {
            MaaCard {
                FlowRow(
                    horizontalArrangement = Arrangement.spacedBy(MaaDesignTokens.Spacing.xs),
                    verticalArrangement = Arrangement.spacedBy(MaaDesignTokens.Spacing.xs),
                ) {
                    MaaToneBadge(
                        text = stringResource(R.string.starsea_progress_cards_fmt, state.openedCardCount, state.totalCardCount),
                        tone = MaaTheme.palette.warning,
                    )
                    MaaToneBadge(
                        text = stringResource(R.string.starsea_progress_chests_fmt, state.openedChestCount, state.totalChestCount),
                        tone = MaaTheme.palette.success,
                    )
                }

                OutlinedTextField(
                    value = state.chestQuery,
                    onValueChange = vm::updateChestQuery,
                    placeholder = { Text(stringResource(R.string.starsea_chest_search_hint)) },
                    leadingIcon = { Icon(Icons.Outlined.Search, contentDescription = null) },
                    trailingIcon = {
                        if (state.chestQuery.isNotEmpty()) {
                            IconButton(onClick = { vm.updateChestQuery("") }) {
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
                        selected = state.chestFilterMode == StarseaChestFilterMode.ALL,
                        onClick = { vm.selectChestFilterMode(StarseaChestFilterMode.ALL) },
                        label = { Text(stringResource(R.string.starsea_chest_filter_all)) },
                    )
                    FilterChip(
                        selected = state.chestFilterMode == StarseaChestFilterMode.UNOPENED,
                        onClick = { vm.selectChestFilterMode(StarseaChestFilterMode.UNOPENED) },
                        label = { Text(stringResource(R.string.starsea_chest_filter_unopened)) },
                    )
                    FilterChip(
                        selected = state.chestFilterMode == StarseaChestFilterMode.OPENED,
                        onClick = { vm.selectChestFilterMode(StarseaChestFilterMode.OPENED) },
                        label = { Text(stringResource(R.string.starsea_chest_filter_opened)) },
                    )
                }

                Row(
                    modifier = Modifier
                        .fillMaxWidth()
                        .horizontalScroll(rememberScrollState()),
                    horizontalArrangement = Arrangement.spacedBy(MaaDesignTokens.Spacing.xs),
                ) {
                    FilterChip(
                        selected = state.chestRegionId == null,
                        onClick = { vm.selectChestRegion(null) },
                        label = { Text(stringResource(R.string.starsea_region_all)) },
                    )
                    for (region in catalog.regions) {
                        FilterChip(
                            selected = state.chestRegionId == region.id,
                            onClick = { vm.selectChestRegion(region.id) },
                            label = { Text(regionLocalizedName(region.names, state.languageTag, region.id)) },
                        )
                    }
                }
            }
        }

        items(items = state.visibleChests, key = { "chest_${it.islet.id}" }) { entry ->
            val regionName = entry.islet.region?.let { rid ->
                catalog.regionById[rid]?.let { regionLocalizedName(it.names, state.languageTag, rid) }
            }.orEmpty()
            MaaCard(
                modifier = Modifier.clickable { vm.inspectIslet(entry.islet.id) },
            ) {
                Row(
                    modifier = Modifier.fillMaxWidth(),
                    horizontalArrangement = Arrangement.spacedBy(MaaDesignTokens.Spacing.md),
                    verticalAlignment = Alignment.CenterVertically,
                ) {
                    HandbookItemIcon(
                        itemName = entry.cardName ?: entry.islet.displayName("zh-CN"),
                        size = 44.dp,
                        locked = !entry.opened,
                        fallback = {
                            Icon(
                                imageVector = Icons.Outlined.CardGiftcard,
                                contentDescription = null,
                                tint = MaterialTheme.colorScheme.primary,
                                modifier = Modifier.size(28.dp),
                            )
                        },
                    )
                    Column(
                        modifier = Modifier.weight(1f),
                        verticalArrangement = Arrangement.spacedBy(MaaDesignTokens.Spacing.xxs),
                    ) {
                        Text(
                            text = entry.cardName ?: stringResource(R.string.starsea_chest_no_card),
                            style = MaterialTheme.typography.titleSmall,
                            fontWeight = FontWeight.SemiBold,
                            color = if (entry.cardName != null) {
                                MaterialTheme.colorScheme.onSurface
                            } else {
                                MaterialTheme.colorScheme.onSurfaceVariant
                            },
                        )
                        Text(
                            text = "${entry.islet.displayName(state.languageTag)} · $regionName",
                            style = MaterialTheme.typography.bodySmall,
                            color = MaterialTheme.colorScheme.onSurfaceVariant,
                        )
                    }
                    FilterChip(
                        selected = entry.opened,
                        onClick = { vm.toggleChestOpened(entry.islet.id) },
                        leadingIcon = if (entry.opened) {
                            { Icon(Icons.Outlined.Check, contentDescription = null, modifier = Modifier.size(14.dp)) }
                        } else {
                            null
                        },
                        label = {
                            Text(
                                stringResource(
                                    if (entry.opened) R.string.starsea_chest_opened_badge else R.string.starsea_chest_unopened_badge,
                                ),
                            )
                        },
                    )
                }
            }
        }
    }
}

@OptIn(ExperimentalLayoutApi::class)
@Composable
private fun StarAnchorPlannerTab(
    state: StarseaWorkbenchUiState,
    vm: StarseaWorkbenchViewModel,
) {
    val catalog = state.catalog ?: return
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
        item(key = "planner_picker") {
            MaaCard {
                Text(
                    text = stringResource(R.string.starsea_planner_hint),
                    style = MaterialTheme.typography.bodySmall,
                    color = MaterialTheme.colorScheme.onSurfaceVariant,
                )

                OutlinedTextField(
                    value = state.plannerQuery,
                    onValueChange = vm::updatePlannerQuery,
                    placeholder = { Text(stringResource(R.string.starsea_planner_search_hint)) },
                    leadingIcon = { Icon(Icons.Outlined.Search, contentDescription = null) },
                    trailingIcon = {
                        if (state.plannerQuery.isNotEmpty()) {
                            IconButton(onClick = { vm.updatePlannerQuery("") }) {
                                Icon(Icons.Outlined.Clear, contentDescription = null)
                            }
                        }
                    },
                    singleLine = true,
                    modifier = Modifier.fillMaxWidth(),
                )

                Row(
                    modifier = Modifier
                        .fillMaxWidth()
                        .horizontalScroll(rememberScrollState()),
                    horizontalArrangement = Arrangement.spacedBy(MaaDesignTokens.Spacing.xs),
                ) {
                    FilterChip(
                        selected = state.plannerCategory == null,
                        onClick = { vm.selectPlannerCategory(null) },
                        label = { Text(stringResource(R.string.starsea_planner_cat_all)) },
                    )
                    for (cat in StarAnchorTargetCategory.entries) {
                        FilterChip(
                            selected = state.plannerCategory == cat,
                            onClick = { vm.selectPlannerCategory(cat) },
                            label = { Text(stringResource(plannerCategoryLabelRes(cat))) },
                        )
                    }
                }

                Row(
                    modifier = Modifier
                        .fillMaxWidth()
                        .horizontalScroll(rememberScrollState()),
                    horizontalArrangement = Arrangement.spacedBy(MaaDesignTokens.Spacing.xs),
                    verticalAlignment = Alignment.CenterVertically,
                ) {
                    FilterChip(
                        selected = state.plannerUncollectedOnly,
                        onClick = vm::togglePlannerUncollectedOnly,
                        label = { Text(stringResource(R.string.starsea_planner_uncollected_only)) },
                    )
                    FilterChip(
                        selected = state.plannerRegionId == null,
                        onClick = { vm.selectPlannerRegion(null) },
                        label = { Text(stringResource(R.string.starsea_region_all)) },
                    )
                    for (region in catalog.regions) {
                        FilterChip(
                            selected = state.plannerRegionId == region.id,
                            onClick = { vm.selectPlannerRegion(region.id) },
                            label = { Text(regionLocalizedName(region.names, state.languageTag, region.id)) },
                        )
                    }
                }

                if (state.plannerResult.selectedTargets.isNotEmpty()) {
                    HorizontalDivider()
                    Row(
                        modifier = Modifier.fillMaxWidth(),
                        horizontalArrangement = Arrangement.SpaceBetween,
                        verticalAlignment = Alignment.CenterVertically,
                    ) {
                        Text(
                            text = stringResource(
                                R.string.starsea_planner_selected_fmt,
                                state.plannerResult.selectedTargets.size,
                            ),
                            style = MaterialTheme.typography.titleSmall,
                            fontWeight = FontWeight.SemiBold,
                        )
                        TextButton(onClick = vm::clearPlannerTargets) {
                            Text(stringResource(R.string.starsea_planner_clear_selected))
                        }
                    }
                    FlowRow(
                        horizontalArrangement = Arrangement.spacedBy(MaaDesignTokens.Spacing.xs),
                        verticalArrangement = Arrangement.spacedBy(MaaDesignTokens.Spacing.xs),
                    ) {
                        for (selected in state.plannerResult.selectedTargets) {
                            InputChip(
                                selected = true,
                                onClick = { vm.togglePlannerTarget(selected.key) },
                                label = { Text(selected.displayName) },
                                trailingIcon = {
                                    Icon(
                                        imageVector = Icons.Outlined.Clear,
                                        contentDescription = null,
                                        modifier = Modifier.size(14.dp),
                                    )
                                },
                            )
                        }
                    }
                }

                HorizontalDivider()

                val shownTargets = state.filteredPlannerTargets.take(MAX_VISIBLE_PLANNER_CHIPS)
                FlowRow(
                    horizontalArrangement = Arrangement.spacedBy(MaaDesignTokens.Spacing.xs),
                    verticalArrangement = Arrangement.spacedBy(MaaDesignTokens.Spacing.xs),
                ) {
                    for (target in shownTargets) {
                        val picked = target.key in state.selectedTargetKeys
                        FilterChip(
                            selected = picked,
                            onClick = { vm.togglePlannerTarget(target.key) },
                            label = { Text(target.displayName, maxLines = 1, overflow = TextOverflow.Ellipsis) },
                        )
                    }
                }
                val overflow = state.filteredPlannerTargets.size - shownTargets.size
                if (overflow > 0) {
                    Text(
                        text = stringResource(R.string.starsea_planner_more_targets_fmt, overflow),
                        style = MaterialTheme.typography.labelSmall,
                        color = MaterialTheme.colorScheme.onSurfaceVariant,
                    )
                }
            }
        }

        if (state.selectedTargetKeys.isEmpty()) {
            item(key = "planner_empty_selection") {
                MaaCard {
                    MaaEmptyState(
                        icon = Icons.Outlined.AutoAwesome,
                        title = stringResource(R.string.starsea_planner_empty_selection),
                        hint = "",
                        modifier = Modifier.padding(vertical = MaaDesignTokens.Spacing.lg),
                    )
                }
            }
        } else if (state.plannerResult.comboGroups.isEmpty()) {
            item(key = "planner_no_match") {
                MaaCard {
                    MaaEmptyState(
                        icon = Icons.Outlined.Explore,
                        title = stringResource(R.string.starsea_planner_no_match),
                        hint = "",
                        modifier = Modifier.padding(vertical = MaaDesignTokens.Spacing.lg),
                    )
                }
            }
        } else {
            for (group in state.plannerResult.comboGroups) {
                item(key = "combo_header_${group.comboKey}") {
                    ComboGroupHeader(group = group)
                }
                items(
                    items = group.recommendations,
                    key = { "rec_${group.comboKey}_${it.islet.id}" },
                ) { rec ->
                    PlannerRecommendationCard(
                        rec = rec,
                        catalog = catalog,
                        languageTag = state.languageTag,
                        onOpenDetail = { vm.inspectIslet(rec.islet.id) },
                    )
                }
            }
        }
    }
}

@Composable
private fun ComboGroupHeader(group: StarAnchorComboGroup) {
    val labelText = group.matchedTargets.joinToString(" + ") { it.displayName }
    Text(
        text = stringResource(R.string.starsea_planner_combo_header_fmt, group.matchedTargets.size, labelText),
        style = MaterialTheme.typography.titleSmall,
        fontWeight = FontWeight.Bold,
        color = MaterialTheme.colorScheme.primary,
        modifier = Modifier.padding(top = MaaDesignTokens.Spacing.xs),
    )
}

@OptIn(ExperimentalLayoutApi::class)
@Composable
private fun PlannerRecommendationCard(
    rec: StarAnchorIsletRecommendation,
    catalog: StarseaCatalog,
    languageTag: String,
    onOpenDetail: () -> Unit,
) {
    var expandedExtra by rememberSaveable(rec.islet.id) { mutableStateOf(false) }
    val regionName = rec.islet.region?.let { rid ->
        catalog.regionById[rid]?.let { regionLocalizedName(it.names, languageTag, rid) }
    } ?: stringResource(R.string.starsea_region_encounter)

    MaaCard(
        modifier = Modifier.clickable(onClick = onOpenDetail),
    ) {
        Row(
            modifier = Modifier.fillMaxWidth(),
            horizontalArrangement = Arrangement.SpaceBetween,
            verticalAlignment = Alignment.CenterVertically,
        ) {
            Column(modifier = Modifier.weight(1f)) {
                Text(
                    text = rec.islet.displayName(languageTag),
                    style = MaterialTheme.typography.titleMedium,
                    fontWeight = FontWeight.Bold,
                )
                Text(
                    text = "$regionName · ${stringResource(isletTypeLabelRes(rec.islet.type))}",
                    style = MaterialTheme.typography.bodySmall,
                    color = MaterialTheme.colorScheme.onSurfaceVariant,
                )
            }
            val missingPinned = rec.missingPinnedCreatureCount
            val missingExtra = rec.missingExtraCreatureCount
            val totalMissing = rec.totalMissingCreatureCount
            if (missingPinned != null && missingExtra != null && totalMissing != null) {
                val badgeText = when {
                    totalMissing == 0 -> stringResource(R.string.starsea_planner_missing_zero)
                    missingPinned > 0 && missingExtra > 0 ->
                        stringResource(R.string.starsea_planner_missing_split_fmt, missingPinned, missingExtra)
                    else ->
                        stringResource(R.string.starsea_planner_missing_single_fmt, totalMissing)
                }
                MaaToneBadge(
                    text = badgeText,
                    tone = if (totalMissing > 0) MaaTheme.palette.info else MaaTheme.palette.success,
                )
            }
        }

        // 置顶显示本岛命中的手选目标与创想卡信息
        FlowRow(
            horizontalArrangement = Arrangement.spacedBy(MaaDesignTokens.Spacing.xs),
            verticalArrangement = Arrangement.spacedBy(MaaDesignTokens.Spacing.xs),
        ) {
            for (target in rec.matchedTargets) {
                MaaToneBadge(
                    text = target.displayName,
                    tone = MaaTheme.palette.warning,
                )
            }
            if (rec.chestCardName != null) {
                SmallTagPill(
                    text = stringResource(R.string.starsea_chest_card_fmt, rec.chestCardName),
                )
            }
        }

        if (rec.extraMissingCreatures.isNotEmpty()) {
            Row(
                modifier = Modifier
                    .fillMaxWidth()
                    .clickable { expandedExtra = !expandedExtra }
                    .padding(vertical = MaaDesignTokens.Spacing.xxs),
                horizontalArrangement = Arrangement.SpaceBetween,
                verticalAlignment = Alignment.CenterVertically,
            ) {
                Text(
                    text = if (expandedExtra) {
                        stringResource(R.string.starsea_planner_collapse_extra)
                    } else {
                        stringResource(R.string.starsea_planner_expand_extra_fmt, rec.extraMissingCreatures.size)
                    },
                    style = MaterialTheme.typography.labelMedium,
                    color = MaterialTheme.colorScheme.primary,
                )
                Icon(
                    imageVector = if (expandedExtra) Icons.Outlined.ExpandLess else Icons.Outlined.ExpandMore,
                    contentDescription = null,
                    tint = MaterialTheme.colorScheme.primary,
                    modifier = Modifier.size(18.dp),
                )
            }
            if (expandedExtra) {
                FlowRow(
                    horizontalArrangement = Arrangement.spacedBy(MaaDesignTokens.Spacing.xs),
                    verticalArrangement = Arrangement.spacedBy(MaaDesignTokens.Spacing.xs),
                ) {
                    for (creature in rec.extraMissingCreatures) {
                        SmallTagPill(text = creature.displayName)
                    }
                }
            }
        }
    }
}

@OptIn(ExperimentalLayoutApi::class)
@Composable
private fun DreamcrownGuideTab(
    state: StarseaWorkbenchUiState,
    vm: StarseaWorkbenchViewModel,
) {
    val quickFact = state.dreamcrownQuickFact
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
        item(key = "dreamcrown_quick_fact") {
            MaaCard(title = stringResource(R.string.starsea_dreamcrown_summary_title)) {
                Text(
                    text = stringResource(
                        R.string.starsea_dreamcrown_rate_fmt,
                        quickFact.baseKingRatePct,
                        quickFact.fertilizedKingRatePct,
                    ),
                    style = MaterialTheme.typography.bodyMedium,
                    fontWeight = FontWeight.SemiBold,
                    color = MaterialTheme.colorScheme.primary,
                )
                Text(
                    text = stringResource(
                        R.string.starsea_dreamcrown_layout_fmt,
                        quickFact.requiredTilledPlots,
                        quickFact.occupiedGridTiles,
                        quickFact.requiredPlantingLevel,
                    ),
                    style = MaterialTheme.typography.bodySmall,
                    color = MaterialTheme.colorScheme.onSurfaceVariant,
                )
                Surface(
                    shape = RoundedCornerShape(MaaTheme.style.radii.inner),
                    color = MaaTheme.palette.warning.container,
                    modifier = Modifier.fillMaxWidth(),
                ) {
                    Column(
                        modifier = Modifier.padding(MaaDesignTokens.Spacing.sm),
                        verticalArrangement = Arrangement.spacedBy(MaaDesignTokens.Spacing.xs),
                    ) {
                        Row(
                            verticalAlignment = Alignment.CenterVertically,
                            horizontalArrangement = Arrangement.spacedBy(MaaDesignTokens.Spacing.xs),
                        ) {
                            Icon(
                                imageVector = Icons.Outlined.WarningAmber,
                                contentDescription = null,
                                tint = MaaTheme.palette.warning.content,
                                modifier = Modifier.size(16.dp),
                            )
                            Text(
                                text = stringResource(R.string.starsea_dreamcrown_roads_warn_title),
                                style = MaterialTheme.typography.labelMedium,
                                fontWeight = FontWeight.SemiBold,
                                color = MaaTheme.palette.warning.content,
                            )
                        }
                        FlowRow(
                            horizontalArrangement = Arrangement.spacedBy(MaaDesignTokens.Spacing.xs),
                            verticalArrangement = Arrangement.spacedBy(MaaDesignTokens.Spacing.xs),
                        ) {
                            for (road in quickFact.plantableRoadsToAvoid) {
                                SmallTagPill(text = road)
                            }
                        }
                    }
                }
            }
        }

        item(key = "dreamcrown_search") {
            OutlinedTextField(
                value = state.dreamcrownQuery,
                onValueChange = vm::updateDreamcrownQuery,
                placeholder = { Text(stringResource(R.string.starsea_dreamcrown_search_hint)) },
                leadingIcon = { Icon(Icons.Outlined.Search, contentDescription = null) },
                trailingIcon = {
                    if (state.dreamcrownQuery.isNotEmpty()) {
                        IconButton(onClick = { vm.updateDreamcrownQuery("") }) {
                            Icon(Icons.Outlined.Clear, contentDescription = null)
                        }
                    }
                },
                singleLine = true,
                modifier = Modifier.fillMaxWidth(),
            )
        }

        items(items = state.dreamcrownNotes, key = { "dc_${it.id}" }) { note ->
            DreamcrownNoteCard(note = note)
        }
    }
}

@Composable
private fun DreamcrownNoteCard(note: DreamcrownGuideNote) {
    val badgeTone = when (note.category) {
        DreamcrownNoteCategory.MUTATION -> MaaTheme.palette.info
        DreamcrownNoteCategory.TECHNIQUE -> MaaTheme.palette.success
        DreamcrownNoteCategory.LAYOUT -> MaaTheme.palette.warning
        DreamcrownNoteCategory.WARNING -> MaaTone(
            container = MaterialTheme.colorScheme.errorContainer,
            content = MaterialTheme.colorScheme.onErrorContainer,
        )
    }
    MaaCard {
        Row(
            modifier = Modifier.fillMaxWidth(),
            horizontalArrangement = Arrangement.SpaceBetween,
            verticalAlignment = Alignment.CenterVertically,
        ) {
            Text(
                text = note.title,
                style = MaterialTheme.typography.titleSmall,
                fontWeight = FontWeight.Bold,
                modifier = Modifier.weight(1f),
            )
            Spacer(modifier = Modifier.width(MaaDesignTokens.Spacing.xs))
            MaaToneBadge(
                text = stringResource(dreamcrownCategoryLabelRes(note.category)),
                tone = badgeTone,
            )
        }
        Text(
            text = note.body,
            style = MaterialTheme.typography.bodyMedium,
            color = MaterialTheme.colorScheme.onSurfaceVariant,
        )
    }
}

@OptIn(ExperimentalLayoutApi::class)
@Composable
private fun IsletDetailDialog(
    islet: StarseaIslet,
    state: StarseaWorkbenchUiState,
    vm: StarseaWorkbenchViewModel,
    onDismiss: () -> Unit,
    onJumpToNeighbor: ((String) -> Unit)?,
) {
    val catalog = state.catalog ?: return
    val visited = islet.id in state.progress.visitedIsletIds
    val hasChest = catalog.hasChest(islet.id)
    val chestOpened = hasChest && islet.id in state.progress.openedChestIsletIds
    val chestCard = catalog.getIsletChestCard(islet.id)
    val similar = remember(islet.id, catalog) { vm.similarIsletsOf(islet) }
    val tiers = islet.levels?.takeIf { it.isNotEmpty() }?.let { lv ->
        if (lv.sum() == 100) lv else listOf(55, 35, 10)
    }

    AlertDialog(
        onDismissRequest = onDismiss,
        title = {
            Text(
                text = islet.displayName(state.languageTag),
                style = MaterialTheme.typography.titleLarge,
                fontWeight = FontWeight.Bold,
            )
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
                    SmallTagPill(text = stringResource(isletTypeLabelRes(islet.type)))
                    if (islet.plus) {
                        MaaToneBadge(
                            text = stringResource(R.string.starsea_advanced_islet_badge),
                            tone = MaaTheme.palette.warning,
                        )
                    }
                    islet.unlockVisits?.let { visits ->
                        SmallTagPill(text = stringResource(R.string.starsea_unlock_visits_fmt, visits))
                    }
                    FilterChip(
                        selected = visited,
                        onClick = { vm.toggleVisited(islet.id) },
                        leadingIcon = if (visited) {
                            { Icon(Icons.Outlined.CheckCircle, contentDescription = null, modifier = Modifier.size(16.dp)) }
                        } else {
                            null
                        },
                        label = {
                            Text(
                                stringResource(
                                    if (visited) R.string.starsea_visited_badge else R.string.starsea_unvisited_badge,
                                ),
                            )
                        },
                    )
                }

                if (tiers != null) {
                    Text(
                        text = stringResource(
                            R.string.starsea_detail_tiers_fmt,
                            tiers.joinToString(" / ") { "$it%" },
                        ),
                        style = MaterialTheme.typography.bodySmall,
                        color = MaterialTheme.colorScheme.onSurfaceVariant,
                    )
                }

                HorizontalDivider()

                // 丰饶宝箱行
                Row(
                    modifier = Modifier.fillMaxWidth(),
                    horizontalArrangement = Arrangement.SpaceBetween,
                    verticalAlignment = Alignment.CenterVertically,
                ) {
                    Column(modifier = Modifier.weight(1f)) {
                        Text(
                            text = stringResource(R.string.starsea_chest_section_title),
                            style = MaterialTheme.typography.titleSmall,
                            fontWeight = FontWeight.SemiBold,
                        )
                        Text(
                            text = when {
                                !hasChest -> stringResource(R.string.starsea_chest_no_chest)
                                chestCard != null -> stringResource(R.string.starsea_chest_card_fmt, chestCard)
                                else -> stringResource(R.string.starsea_chest_no_card)
                            },
                            style = MaterialTheme.typography.bodySmall,
                            color = MaterialTheme.colorScheme.onSurfaceVariant,
                        )
                    }
                    if (hasChest) {
                        MaaOutlinedButton(
                            onClick = { vm.toggleChestOpened(islet.id) },
                            contentPadding = PaddingValues(horizontal = 10.dp, vertical = 6.dp),
                        ) {
                            Text(
                                text = stringResource(
                                    if (chestOpened) R.string.starsea_chest_toggle_close else R.string.starsea_chest_toggle_open,
                                ),
                                style = MaterialTheme.typography.labelSmall,
                            )
                        }
                    }
                }

                if (islet.specialties.isNotEmpty()) {
                    HorizontalDivider()
                    Text(
                        text = stringResource(R.string.starsea_detail_specialties),
                        style = MaterialTheme.typography.titleSmall,
                        fontWeight = FontWeight.SemiBold,
                    )
                    FlowRow(
                        horizontalArrangement = Arrangement.spacedBy(MaaDesignTokens.Spacing.xs),
                        verticalArrangement = Arrangement.spacedBy(MaaDesignTokens.Spacing.xs),
                    ) {
                        for (spec in islet.specialties) {
                            val label = catalog.items[spec.itemId.toString()]?.let { map ->
                                regionLocalizedName(map, state.languageTag, spec.itemId.toString())
                            } ?: spec.itemId.toString()
                            SmallTagPill(text = label)
                        }
                    }
                }

                val allCreatureIds = (islet.creatures.fish + islet.creatures.shore + islet.creatures.insects).distinct()
                if (allCreatureIds.isNotEmpty()) {
                    HorizontalDivider()
                    Text(
                        text = "${stringResource(R.string.starsea_detail_creatures)} (${allCreatureIds.size})",
                        style = MaterialTheme.typography.titleSmall,
                        fontWeight = FontWeight.SemiBold,
                    )
                    FlowRow(
                        horizontalArrangement = Arrangement.spacedBy(MaaDesignTokens.Spacing.xs),
                        verticalArrangement = Arrangement.spacedBy(MaaDesignTokens.Spacing.xs),
                    ) {
                        for (cid in allCreatureIds) {
                            val idStr = cid.toString()
                            val caught = state.collectedCreatureIds?.contains(idStr) == true
                            val name = state.harvestCatalog?.byId?.get(idStr)?.let { sp ->
                                when {
                                    state.languageTag.startsWith("en", ignoreCase = true) -> sp.nameEn.ifBlank { sp.name }
                                    state.languageTag.contains("TW", ignoreCase = true) -> sp.nameTw.ifBlank { sp.name }
                                    else -> sp.name
                                }
                            } ?: catalog.items[idStr]?.let {
                                regionLocalizedName(it, state.languageTag, idStr)
                            } ?: idStr
                            if (caught) {
                                MaaToneBadge(
                                    text = name,
                                    tone = MaaTheme.palette.success,
                                    icon = Icons.Outlined.Check,
                                )
                            } else {
                                SmallTagPill(text = name)
                            }
                        }
                    }
                }

                if (islet.neighbors.isNotEmpty()) {
                    HorizontalDivider()
                    Text(
                        text = stringResource(R.string.starsea_detail_neighbors),
                        style = MaterialTheme.typography.titleSmall,
                        fontWeight = FontWeight.SemiBold,
                    )
                    FlowRow(
                        horizontalArrangement = Arrangement.spacedBy(MaaDesignTokens.Spacing.xs),
                        verticalArrangement = Arrangement.spacedBy(MaaDesignTokens.Spacing.xs),
                    ) {
                        for (nbId in islet.neighbors) {
                            if (onJumpToNeighbor != null) {
                                MaaOutlinedButton(
                                    onClick = {
                                        onDismiss()
                                        onJumpToNeighbor(nbId)
                                    },
                                    contentPadding = PaddingValues(horizontal = 10.dp, vertical = 4.dp),
                                ) {
                                    Text(nbId)
                                }
                            } else {
                                SmallTagPill(text = nbId)
                            }
                        }
                    }
                }

                if (similar.isNotEmpty()) {
                    HorizontalDivider()
                    Text(
                        text = stringResource(R.string.starsea_detail_similar),
                        style = MaterialTheme.typography.titleSmall,
                        fontWeight = FontWeight.SemiBold,
                    )
                    FlowRow(
                        horizontalArrangement = Arrangement.spacedBy(MaaDesignTokens.Spacing.xs),
                        verticalArrangement = Arrangement.spacedBy(MaaDesignTokens.Spacing.xs),
                    ) {
                        for ((other, common) in similar) {
                            FilterChip(
                                selected = false,
                                onClick = { vm.inspectIslet(other.id) },
                                label = {
                                    Text(
                                        "${other.displayName(state.languageTag)} (${
                                            stringResource(R.string.starsea_detail_similar_common_fmt, common)
                                        })",
                                    )
                                },
                            )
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
private fun SmallTagPill(text: String) {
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
            modifier = Modifier.padding(horizontal = 8.dp, vertical = 4.dp),
        )
    }
}

@Composable
private fun rememberStarseaLanguageTag(): String {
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

private fun regionLocalizedName(
    names: Map<String, String>,
    languageTag: String,
    fallback: String,
): String {
    val preferred = when {
        languageTag.startsWith("en", ignoreCase = true) -> names["en"]
        languageTag.contains("TW", ignoreCase = true) -> names["zh-TW"]
        else -> names["zh-CN"]
    }
    return preferred?.takeIf { it.isNotBlank() }
        ?: names["zh-CN"]?.takeIf { it.isNotBlank() }
        ?: names.values.firstOrNull { it.isNotBlank() }
        ?: fallback
}

@StringRes
private fun starseaTabLabelRes(tab: StarseaTab): Int = when (tab) {
    StarseaTab.ISLETS -> R.string.starsea_tab_islets
    StarseaTab.CHESTS -> R.string.starsea_tab_chests
    StarseaTab.PLANNER -> R.string.starsea_tab_planner
    StarseaTab.DREAMCROWN -> R.string.starsea_tab_dreamcrown
}

@StringRes
private fun isletTypeLabelRes(type: String): Int = when (type) {
    "riverFish" -> R.string.starsea_type_river_fish
    "seaFish" -> R.string.starsea_type_sea_fish
    "fish" -> R.string.starsea_type_fish
    "shore" -> R.string.starsea_type_shore
    "insect" -> R.string.starsea_type_insect
    "specialty" -> R.string.starsea_type_specialty
    "ore" -> R.string.starsea_type_ore
    "crop" -> R.string.starsea_type_crop
    "play" -> R.string.starsea_type_play
    else -> R.string.starsea_type_encounter
}

@StringRes
private fun plannerCategoryLabelRes(category: StarAnchorTargetCategory): Int = when (category) {
    StarAnchorTargetCategory.FLOWER_FAMILY -> R.string.starsea_planner_cat_flower
    StarAnchorTargetCategory.SPECIALTY -> R.string.starsea_planner_cat_specialty
    StarAnchorTargetCategory.INSECT -> R.string.starsea_planner_cat_insect
    StarAnchorTargetCategory.SHORE -> R.string.starsea_planner_cat_shore
    StarAnchorTargetCategory.RIVER_FISH -> R.string.starsea_planner_cat_river_fish
    StarAnchorTargetCategory.SEA_FISH -> R.string.starsea_planner_cat_sea_fish
    StarAnchorTargetCategory.CHEST_CARD -> R.string.starsea_planner_cat_chest_card
}

@StringRes
private fun dreamcrownCategoryLabelRes(category: DreamcrownNoteCategory): Int = when (category) {
    DreamcrownNoteCategory.MUTATION -> R.string.starsea_dreamcrown_cat_mutation
    DreamcrownNoteCategory.TECHNIQUE -> R.string.starsea_dreamcrown_cat_technique
    DreamcrownNoteCategory.LAYOUT -> R.string.starsea_dreamcrown_cat_layout
    DreamcrownNoteCategory.WARNING -> R.string.starsea_dreamcrown_cat_warning
}
