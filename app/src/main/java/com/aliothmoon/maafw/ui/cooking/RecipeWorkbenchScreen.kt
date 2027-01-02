package com.aliothmoon.maafw.ui.cooking

import com.aliothmoon.maafw.ui.components.PetitHelpButton
import androidx.compose.foundation.BorderStroke
import androidx.compose.foundation.background
import androidx.compose.foundation.border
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
import androidx.compose.foundation.lazy.grid.GridCells
import androidx.compose.foundation.lazy.grid.LazyVerticalGrid
import androidx.compose.foundation.lazy.grid.items
import androidx.compose.foundation.rememberScrollState
import androidx.compose.foundation.shape.CircleShape
import androidx.compose.foundation.shape.RoundedCornerShape
import androidx.compose.foundation.text.KeyboardOptions
import androidx.compose.foundation.verticalScroll
import androidx.compose.material.icons.Icons
import androidx.compose.material.icons.automirrored.filled.ArrowBack
import androidx.compose.material.icons.outlined.AutoAwesome
import androidx.compose.material.icons.outlined.Block
import androidx.compose.material.icons.outlined.Bolt
import androidx.compose.material.icons.outlined.Check
import androidx.compose.material.icons.outlined.Close
import androidx.compose.material.icons.outlined.Eco
import androidx.compose.material.icons.outlined.Groups
import androidx.compose.material.icons.outlined.RestaurantMenu
import androidx.compose.material.icons.outlined.Search
import androidx.compose.material.icons.outlined.Sort
import androidx.compose.material3.AlertDialog
import androidx.compose.material3.Card
import androidx.compose.material3.CardDefaults
import androidx.compose.material3.CircularProgressIndicator
import androidx.compose.material3.ExperimentalMaterial3Api
import androidx.compose.material3.FilledTonalButton
import androidx.compose.material3.FilterChip
import androidx.compose.material3.HorizontalDivider
import androidx.compose.material3.Icon
import androidx.compose.material3.IconButton
import androidx.compose.material3.MaterialTheme
import androidx.compose.material3.OutlinedTextField
import androidx.compose.material3.PrimaryScrollableTabRow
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
import androidx.compose.runtime.collectAsState
import androidx.compose.runtime.getValue
import androidx.compose.runtime.mutableStateOf
import androidx.compose.runtime.remember
import androidx.compose.runtime.rememberCoroutineScope
import androidx.compose.runtime.setValue
import androidx.compose.ui.Alignment
import androidx.compose.ui.Modifier
import androidx.compose.ui.draw.alpha
import androidx.compose.ui.draw.clip
import androidx.compose.ui.graphics.Color
import androidx.compose.ui.graphics.luminance
import androidx.compose.ui.platform.LocalConfiguration
import androidx.compose.ui.platform.LocalContext
import androidx.compose.ui.res.stringResource
import androidx.compose.ui.text.font.FontWeight
import androidx.compose.ui.text.input.KeyboardType
import androidx.compose.ui.text.style.TextOverflow
import androidx.compose.ui.unit.dp
import androidx.lifecycle.compose.collectAsStateWithLifecycle
import com.aliothmoon.maafw.MaaFwApp
import com.aliothmoon.maafw.R
import com.aliothmoon.maafw.cooking.ALL_FISH_RESERVE_KEY
import com.aliothmoon.maafw.cooking.COOKING_UNLIMITED_PORTIONS
import com.aliothmoon.maafw.cooking.CookingAppliance
import com.aliothmoon.maafw.cooking.CookingBackpackStore
import com.aliothmoon.maafw.cooking.CookingCategory
import com.aliothmoon.maafw.cooking.CookingDetailsCatalog
import com.aliothmoon.maafw.cooking.CookingIngredientPolicy
import com.aliothmoon.maafw.cooking.CookingPlanDocument
import com.aliothmoon.maafw.cooking.CookingPlanEntry
import com.aliothmoon.maafw.cooking.CookingPlanner
import com.aliothmoon.maafw.cooking.CookingQuality
import com.aliothmoon.maafw.cooking.CookingRecipe
import com.aliothmoon.maafw.cooking.MAX_COOKING_PLAN_ENTRIES
import com.aliothmoon.maafw.cooking.MAX_COOKING_PLAN_ROUNDS
import com.aliothmoon.maafw.cooking.RecipeCollectionState
import com.aliothmoon.maafw.cooking.RecipeCollectionStore
import com.aliothmoon.maafw.creature.MultiNeighborCombinator
import com.aliothmoon.maafw.creature.MultiNeighborGiftFilter
import com.aliothmoon.maafw.neighbor.GiftReaction
import com.aliothmoon.maafw.stats.AccountScopedStatsBus
import com.aliothmoon.maafw.theme.MaaDesignTokens
import com.aliothmoon.maafw.ui.components.MaaButton
import com.aliothmoon.maafw.ui.components.MaaChoiceChip
import com.aliothmoon.maafw.ui.components.MaaModalSheet
import com.aliothmoon.maafw.ui.components.MaaOutlinedButton
import com.aliothmoon.maafw.ui.components.MaaSheetHeader
import com.aliothmoon.maafw.ui.handbook.ClearableFilterSnapshot
import com.aliothmoon.maafw.ui.handbook.HandbookActiveFilterChip
import com.aliothmoon.maafw.ui.handbook.HandbookActiveFilterChipsBar
import com.aliothmoon.maafw.ui.handbook.HandbookFilterOption
import com.aliothmoon.maafw.ui.handbook.HandbookItemIcon
import com.aliothmoon.maafw.ui.handbook.HandbookMultiFilterSelector
import com.aliothmoon.maafw.ui.handbook.HandbookProgressGroup
import com.aliothmoon.maafw.ui.handbook.HandbookProgressPill
import com.aliothmoon.maafw.ui.handbook.HandbookProgressSection
import com.aliothmoon.maafw.ui.handbook.HandbookProgressSheet
import com.aliothmoon.maafw.ui.handbook.HandbookProgressUndoState
import com.aliothmoon.maafw.ui.handbook.ProgressBatchAction
import java.io.File
import java.util.Locale
import kotlin.math.ceil
import kotlinx.coroutines.Dispatchers
import kotlinx.coroutines.launch
import kotlinx.coroutines.withContext

private enum class RecipeWorkbenchTab {
    CATALOG,
    INVENTORY,
    DISPOSAL,
    EXPLORE,
}

/**
 * 菜谱工作台二级页：
 * 支持离线检索全部 165 道菜谱，按厨具/分类/品质/零稀有食材/仅看可做与体力/性价比/卖出收益多维筛选排序（#1633），
 * 并联动账号背包食材库存、多鱼分星级保留、自定义食材组、螃蟹防误烧护栏、格连料理处置预选（#1510）与料理扫描/独立菜谱探索。
 */
@OptIn(ExperimentalMaterial3Api::class)
@Composable
fun RecipeWorkbenchScreen(
    onBack: () -> Unit,
    modifier: Modifier = Modifier,
    backpackStore: CookingBackpackStore? = null,
    collectionStore: RecipeCollectionStore? = null,
    onAddToCookingPlan: ((CookingRecipe, Int) -> Unit)? = null,
    onApplyCookingPlan: ((CookingPlanDocument) -> Unit)? = null,
    onLaunchDishScan: (() -> Unit)? = null,
    onLaunchDishPreselect: ((String) -> Unit)? = null,
    onLaunchCookingInventoryScan: (() -> Unit)? = null,
    onLaunchCookingRecipeScan: (() -> Unit)? = null,
    onLaunchRecipeExplore: ((String) -> Unit)? = null,
    isTaskRunning: Boolean = false,
    onStopTask: (() -> Unit)? = null,
    snackbarHostState: SnackbarHostState = remember { SnackbarHostState() },
) {
    val context = LocalContext.current
    val uiScope = rememberCoroutineScope()
    val effectiveBackpackStore = remember(context, backpackStore) {
        backpackStore
            ?: (context.applicationContext as? MaaFwApp)?.getOrCreateCookingBackpackStore(deferInitialLoad = true)
            ?: CookingBackpackStore(
                initialDir = File(context.applicationContext.filesDir, "account_stats/backpack_default"),
                deferInitialLoad = true,
            )
    }
    val effectiveCollectionStore = remember(context, effectiveBackpackStore, collectionStore) {
        collectionStore
            ?: (context.applicationContext as? MaaFwApp)?.getOrCreateRecipeCollectionStore(deferInitialLoad = true)
            ?: RecipeCollectionStore(
                initialDir = effectiveBackpackStore.activeDir(),
                deferInitialLoad = true,
            )
    }
    val backpackState by effectiveBackpackStore.state.collectAsState()
    val collectionState by effectiveCollectionStore.state.collectAsState()
    val registryState by AccountScopedStatsBus.registryState.collectAsStateWithLifecycle()
    val accountScopeKey = remember(registryState.activeAccountKey, collectionState) {
        "${registryState.activeAccountKey}|${effectiveCollectionStore.activeDir().absolutePath}"
    }

    var activeTab by remember { mutableStateOf(RecipeWorkbenchTab.CATALOG) }
    var rawRecipes by remember { mutableStateOf<List<CookingRecipe>>(emptyList()) }
    var detailsCatalog by remember { mutableStateOf(CookingDetailsCatalog.EMPTY) }
    var loading by remember { mutableStateOf(true) }
    var filterSnapshot by remember { mutableStateOf(ClearableFilterSnapshot(RecipeWorkbenchFilter())) }
    val filter = filterSnapshot.current
    var detailStack by remember { mutableStateOf<List<String>>(emptyList()) }
    var progressSheetOpen by remember { mutableStateOf(false) }
    var showLevelDialog by remember { mutableStateOf(false) }
    var progressUndoByAccount by remember {
        mutableStateOf<Map<String, HandbookProgressUndoState>>(emptyMap())
    }
    val currentUndoState = progressUndoByAccount[accountScopeKey] ?: HandbookProgressUndoState.EMPTY

    fun mutateFilter(next: RecipeWorkbenchFilter) {
        filterSnapshot = filterSnapshot.mutate(next)
    }

    fun clearAllFilters() {
        filterSnapshot = filterSnapshot.clearAll(RecipeWorkbenchFilter())
    }

    fun undoClearFilters() {
        filterSnapshot = filterSnapshot.undoClear()
    }

    LaunchedEffect(context, effectiveBackpackStore, effectiveCollectionStore) {
        loading = true
        val (recipes, details) = withContext(Dispatchers.IO) {
            effectiveBackpackStore.ensureLoaded()
            if (collectionStore == null) {
                effectiveCollectionStore.switchDir(effectiveBackpackStore.activeDir())
            } else {
                effectiveCollectionStore.ensureLoaded()
            }
            CookingPlanner.loadCatalogFromAssets(context) to CookingDetailsCatalog.fromAssets(context)
        }
        rawRecipes = recipes
        detailsCatalog = details
        loading = false
    }

    val usableInventory = remember(backpackState, detailsCatalog) {
        effectiveBackpackStore.usableStockMap(detailsCatalog)
    }
    val recipesByName = remember(rawRecipes) { rawRecipes.associateBy { it.name } }
    val entries = remember(rawRecipes, detailsCatalog, usableInventory, backpackState.crabGuardEnabled) {
        buildRecipeEntries(
            recipes = rawRecipes,
            detailsCatalog = detailsCatalog,
            usableInventory = usableInventory,
            crabGuardEnabled = backpackState.crabGuardEnabled,
        )
    }
    val entriesById = remember(entries) { entries.associateBy { it.recipe.id } }
    val activeDetailEntry = detailStack.lastOrNull()?.let { entriesById[it] }
    val previousDetailEntry = if (detailStack.size >= 2) entriesById[detailStack[detailStack.size - 2]] else null
    val collectedCount = remember(entries, collectionState.collectedIds) {
        entries.count { it.recipe.id in collectionState.collectedIds }
    }
    val filteredEntries = remember(entries, filter, collectionState.collectedIds) {
        filterAndSortRecipes(entries, filter, collectionState.collectedIds)
    }
    val craftableCandidates = remember(filteredEntries, entries) {
        filteredEntries.filter { (it.craftableDishes ?: 0) > 0 }
            .ifEmpty { entries.filter { (it.craftableDishes ?: 0) > 0 } }
    }
    val gridColumns = if (LocalConfiguration.current.screenWidthDp >= 700) 3 else 2

    val undoActionLabel = stringResource(R.string.hb_exp_recipe_undo_action)

    fun toggleRecipeCollected(recipeId: String) {
        val recipeName = entriesById[recipeId]?.recipe?.name ?: recipeId
        val targetScope = accountScopeKey
        uiScope.launch {
            val res = withContext(Dispatchers.IO) {
                effectiveCollectionStore.toggleCollectedWithUndo(recipeId)
            }
            val mutation = res.getOrNull() ?: return@launch
            val handle = mutation.undoHandle ?: return@launch
            progressUndoByAccount = progressUndoByAccount.toMutableMap().apply {
                val existing = this[targetScope] ?: HandbookProgressUndoState.EMPTY
                this[targetScope] = existing.invalidateForExternalChange(setOf(recipeId))
            }
            val nowCollected = mutation.state.isCollected(recipeId)
            val msg = context.getString(
                if (nowCollected) R.string.hb_exp_recipe_undo_collected_fmt else R.string.hb_exp_recipe_undo_uncollected_fmt,
                recipeName,
            )
            snackbarHostState.currentSnackbarData?.dismiss()
            val snackRes = snackbarHostState.showSnackbar(
                message = msg,
                actionLabel = undoActionLabel,
                duration = SnackbarDuration.Short,
            )
            if (snackRes == SnackbarResult.ActionPerformed) {
                withContext(Dispatchers.IO) {
                    effectiveCollectionStore.undoCollected(handle)
                }
            }
        }
    }

    fun applyProgressBatch(targetKey: String, itemIds: List<String>, action: ProgressBatchAction) {
        val targetScope = accountScopeKey
        val prevUndo = progressUndoByAccount[targetScope] ?: HandbookProgressUndoState.EMPTY
        val currentIds = collectionState.collectedIds
        val (nextUndo, nextIds) = prevUndo.recordOperation(
            targetKey = targetKey,
            itemIds = itemIds,
            currentCollectedIds = currentIds,
            action = action,
        )
        if (nextIds == currentIds) return
        val delta = LinkedHashMap<String, Boolean>()
        for (id in itemIds) {
            val was = id in currentIds
            val now = id in nextIds
            if (was != now) delta[id] = now
        }
        if (delta.isEmpty()) return
        uiScope.launch {
            val res = withContext(Dispatchers.IO) {
                effectiveCollectionStore.applyCollectedStatesWithUndo(delta)
            }
            if (res.isSuccess) {
                progressUndoByAccount = progressUndoByAccount + (targetScope to nextUndo)
            }
        }
    }

    fun undoProgressBatch(targetKey: String) {
        val targetScope = accountScopeKey
        val prevUndo = progressUndoByAccount[targetScope] ?: return
        val entry = prevUndo.entryFor(targetKey) ?: return
        val outcome = prevUndo.undoOperation(targetKey, collectionState.collectedIds) ?: return
        val (nextUndo, _) = outcome
        uiScope.launch {
            val res = withContext(Dispatchers.IO) {
                effectiveCollectionStore.applyCollectedStatesWithUndo(entry.previousStates)
            }
            if (res.isSuccess) {
                progressUndoByAccount = progressUndoByAccount + (targetScope to nextUndo)
            }
        }
    }

    Scaffold(
        modifier = modifier.fillMaxSize(),
        snackbarHost = { SnackbarHost(snackbarHostState) },
        topBar = {
            TopAppBar(
                title = {
                    Row(
                        verticalAlignment = Alignment.CenterVertically,
                        horizontalArrangement = Arrangement.spacedBy(8.dp),
                    ) {
                        Text(
                            text = stringResource(R.string.recipe_workbench_title),
                            maxLines = 1,
                            overflow = TextOverflow.Ellipsis,
                        )
                        HandbookProgressPill(
                            label = stringResource(R.string.hb_exp_progress_pill_collected),
                            collected = if (!loading) collectedCount else null,
                            total = entries.size,
                            onClick = { progressSheetOpen = true },
                        )
                    }
                },
                navigationIcon = {
                    IconButton(onClick = onBack) {
                        Icon(
                            imageVector = Icons.AutoMirrored.Filled.ArrowBack,
                            contentDescription = stringResource(R.string.recipe_workbench_back),
                        )
                    }
                },
                actions = {
                    if (filter.hasActiveFilters) {
                        TextButton(onClick = ::clearAllFilters) {
                            Text(stringResource(R.string.recipe_workbench_reset_filters))
                        }
                    }
                    PetitHelpButton(workbenchId = "cooking")
                },
            )
        },
    ) { innerPadding ->
        Column(modifier = Modifier.fillMaxSize().padding(innerPadding)) {
            PrimaryScrollableTabRow(
                selectedTabIndex = activeTab.ordinal,
                edgePadding = 12.dp,
            ) {
                Tab(
                    selected = activeTab == RecipeWorkbenchTab.CATALOG,
                    onClick = { activeTab = RecipeWorkbenchTab.CATALOG },
                    text = { Text(stringResource(R.string.recipe_workbench_tab_catalog), maxLines = 1, overflow = TextOverflow.Ellipsis) },
                )
                Tab(
                    selected = activeTab == RecipeWorkbenchTab.INVENTORY,
                    onClick = { activeTab = RecipeWorkbenchTab.INVENTORY },
                    text = { Text(stringResource(R.string.recipe_workbench_tab_inventory), maxLines = 1, overflow = TextOverflow.Ellipsis) },
                )
                Tab(
                    selected = activeTab == RecipeWorkbenchTab.DISPOSAL,
                    onClick = { activeTab = RecipeWorkbenchTab.DISPOSAL },
                    text = { Text(stringResource(R.string.dish_sell_tab_label), maxLines = 1, overflow = TextOverflow.Ellipsis) },
                )
                Tab(
                    selected = activeTab == RecipeWorkbenchTab.EXPLORE,
                    onClick = { activeTab = RecipeWorkbenchTab.EXPLORE },
                    text = { Text(stringResource(R.string.cook_scan_tab_label), maxLines = 1, overflow = TextOverflow.Ellipsis) },
                )
            }

            if (activeTab == RecipeWorkbenchTab.INVENTORY) {
                RecipeInventoryPolicyTab(
                    backpackState = backpackState,
                    detailsCatalog = detailsCatalog,
                    onToggleCrabGuard = { enabled -> effectiveBackpackStore.setCrabGuardEnabled(enabled) },
                    onUpdateExcludedItems = { next ->
                        uiScope.launch(Dispatchers.IO) {
                            effectiveBackpackStore.setExcludedItems(next)
                        }
                    },
                    onUpdateAllFishReserve = { rule ->
                        effectiveBackpackStore.updateReserve(ALL_FISH_RESERVE_KEY, rule)
                    },
                    onUpsertGroup = { grp -> effectiveBackpackStore.upsertIngredientGroup(grp) },
                    onDeleteGroup = { gid -> effectiveBackpackStore.deleteIngredientGroup(gid) },
                    onSetIngredientCount = { id, star, count, starred ->
                        effectiveBackpackStore.setIngredientCount(id, star, count, starred)
                    },
                    modifier = Modifier.fillMaxSize(),
                )
            } else if (activeTab == RecipeWorkbenchTab.DISPOSAL) {
                DishShopPanel(
                    onLaunchDishScan = { onLaunchDishScan?.invoke() },
                    onLaunchDishPreselect = { planJson -> onLaunchDishPreselect?.invoke(planJson) },
                    recipesByName = recipesByName,
                    isTaskRunning = isTaskRunning,
                    onStopTask = onStopTask,
                    modifier = Modifier.fillMaxSize(),
                )
            } else if (activeTab == RecipeWorkbenchTab.EXPLORE) {
                CookingExplorePanel(
                    onTriggerInventoryScan = { onLaunchCookingInventoryScan?.invoke() },
                    onTriggerRecipeScan = { onLaunchCookingRecipeScan?.invoke() },
                    onStartRecipeExplore = { cfg ->
                        // 透传当前账号实时禁用物品清单与螃蟹护栏，避免独立探索绕过背包安全策略。
                        val launchCfg = cfg.copy(
                            excludedItems = backpackState.excludedItems.toSet(),
                            crabGuardEnabled = backpackState.crabGuardEnabled,
                        )
                        onLaunchRecipeExplore?.invoke(launchCfg.toActionParamJson())
                    },
                    isTaskRunning = isTaskRunning,
                    onStopRunningTask = onStopTask,
                    modifier = Modifier.fillMaxSize(),
                )
            } else {
                // PR #1902/#1903：菜谱收集进度弹窗快捷入口 + 烹饪等级设置入口
                if (!loading) {
                    RecipeCollectionProgressBar(
                        collectedCount = collectedCount,
                        totalCount = entries.size,
                        filteredCount = filteredEntries.size,
                        cookingLevel = collectionState.cookingLevel,
                        onOpenProgressSheet = { progressSheetOpen = true },
                        onEditCookingLevel = { showLevelDialog = true },
                        modifier = Modifier
                            .fillMaxWidth()
                            .padding(horizontal = 12.dp, vertical = 4.dp),
                    )
                }

                RecipeSearchAndFilterPanel(
                    entries = entries,
                    filter = filter,
                    canUndoClear = filterSnapshot.canUndoClear,
                    hasInventory = usableInventory.isNotEmpty(),
                    onFilterChange = ::mutateFilter,
                    onRemoveChip = { chip -> mutateFilter(removeRecipeFilterChip(filter, chip)) },
                    onClearAll = ::clearAllFilters,
                    onUndoClear = ::undoClearFilters,
                    modifier = Modifier.fillMaxWidth(),
                )

                if (!loading && filteredEntries.isNotEmpty()) {
                    Text(
                        text = stringResource(R.string.recipe_col_tap_icon_hint),
                        style = MaterialTheme.typography.labelSmall,
                        color = MaterialTheme.colorScheme.onSurfaceVariant,
                        modifier = Modifier.padding(horizontal = 14.dp, vertical = 2.dp),
                    )
                }

                if (!loading && usableInventory.isNotEmpty() && onApplyCookingPlan != null) {
                    InventoryPlanActionBanner(
                        craftableCount = craftableCandidates.size,
                        onGeneratePlan = {
                            val generated = buildInventoryCookingPlanDocument(
                                entries = craftableCandidates,
                                usableInventory = usableInventory,
                                crabGuardEnabled = backpackState.crabGuardEnabled,
                            )
                            if (generated == null) {
                                uiScope.launch {
                                    snackbarHostState.currentSnackbarData?.dismiss()
                                    snackbarHostState.showSnackbar(
                                        context.getString(R.string.recipe_workbench_plan_no_craftable),
                                    )
                                }
                            } else {
                                onApplyCookingPlan(generated)
                            }
                        },
                        modifier = Modifier
                            .fillMaxWidth()
                            .padding(horizontal = 12.dp, vertical = 4.dp),
                    )
                }

                when {
                    loading -> Box(Modifier.fillMaxSize(), contentAlignment = Alignment.Center) {
                        Column(
                            horizontalAlignment = Alignment.CenterHorizontally,
                            verticalArrangement = Arrangement.spacedBy(12.dp),
                        ) {
                            CircularProgressIndicator()
                            Text(
                                text = stringResource(R.string.recipe_workbench_loading),
                                style = MaterialTheme.typography.bodyMedium,
                                color = MaterialTheme.colorScheme.onSurfaceVariant,
                            )
                        }
                    }

                    filteredEntries.isEmpty() -> Box(
                        modifier = Modifier.fillMaxSize().padding(24.dp),
                        contentAlignment = Alignment.Center,
                    ) {
                        Column(
                            horizontalAlignment = Alignment.CenterHorizontally,
                            verticalArrangement = Arrangement.spacedBy(8.dp),
                        ) {
                            Icon(
                                imageVector = Icons.Outlined.RestaurantMenu,
                                contentDescription = null,
                                tint = MaterialTheme.colorScheme.onSurfaceVariant,
                                modifier = Modifier.size(36.dp),
                            )
                            Text(
                                text = stringResource(R.string.recipe_workbench_empty_title),
                                style = MaterialTheme.typography.titleMedium,
                                fontWeight = FontWeight.SemiBold,
                            )
                            Text(
                                text = stringResource(R.string.recipe_workbench_empty_desc),
                                style = MaterialTheme.typography.bodySmall,
                                color = MaterialTheme.colorScheme.onSurfaceVariant,
                            )
                            if (filter.hasActiveFilters) {
                                Spacer(Modifier.height(4.dp))
                                MaaOutlinedButton(onClick = ::clearAllFilters) {
                                    Text(stringResource(R.string.recipe_workbench_reset_filters))
                                }
                            }
                        }
                    }

                    else -> LazyVerticalGrid(
                        columns = GridCells.Fixed(gridColumns),
                        modifier = Modifier.fillMaxSize(),
                        contentPadding = PaddingValues(start = 12.dp, end = 12.dp, top = 6.dp, bottom = 24.dp),
                        horizontalArrangement = Arrangement.spacedBy(10.dp),
                        verticalArrangement = Arrangement.spacedBy(10.dp),
                    ) {
                        items(items = filteredEntries, key = { it.recipe.id }) { entry ->
                            val isCollected = entry.recipe.id in collectionState.collectedIds
                            RecipeGridCard(
                                entry = entry,
                                collected = isCollected,
                                onToggleCollected = { toggleRecipeCollected(entry.recipe.id) },
                                onClick = { detailStack = listOf(entry.recipe.id) },
                            )
                        }
                    }
                }
            }
        }
    }

    activeDetailEntry?.let { activeEntry ->
        RecipeDetailDialog(
            entry = activeEntry,
            onDismiss = { detailStack = emptyList() },
            allEntries = entries,
            previousEntry = previousDetailEntry,
            collected = activeEntry.recipe.id in collectionState.collectedIds,
            onToggleCollected = { toggleRecipeCollected(activeEntry.recipe.id) },
            onNavigateBack = { detailStack = popRecipeDetail(detailStack) },
            onNavigateToRecipe = { targetId -> detailStack = pushRecipeDetail(detailStack, targetId) },
            onAddToCookingPlan = onAddToCookingPlan,
        )
    }

    // 页头进度明细弹窗 (#1903)：料理按快捷分组（零稀有基础菜/主食）、厨具与菜式三视角全选/清空与原位撤销
    if (progressSheetOpen && !loading) {
        val allRecipeIds = remember(entries) { entries.map { it.recipe.id } }
        val zeroRareIds = remember(entries) { entries.filter { it.zeroRareIngredients }.map { it.recipe.id } }
        val stapleIds = remember(entries) { entries.filter { isStapleRecipe(it.recipe) }.map { it.recipe.id } }
        val quickGroups = buildList {
            if (zeroRareIds.isNotEmpty()) {
                add(
                    HandbookProgressGroup(
                        id = "zero_rare",
                        sectionKey = "quick",
                        title = stringResource(R.string.hb_exp_progress_group_zero_rare),
                        itemIds = zeroRareIds,
                    ),
                )
            }
            if (stapleIds.isNotEmpty()) {
                add(
                    HandbookProgressGroup(
                        id = "staple",
                        sectionKey = "quick",
                        title = stringResource(R.string.hb_exp_progress_group_staple),
                        itemIds = stapleIds,
                    ),
                )
            }
        }
        val applianceGroups = listOf(
            CookingAppliance.POT,
            CookingAppliance.OVEN,
            CookingAppliance.JUICER,
            CookingAppliance.ANY,
        ).mapNotNull { app ->
            val ids = entries.filter { it.recipe.appliance == app }.map { it.recipe.id }
            if (ids.isEmpty()) null else HandbookProgressGroup(
                id = app.name,
                sectionKey = "appliance",
                title = stringResource(applianceLabelRes(app)),
                itemIds = ids,
            )
        }
        val categoryGroups = listOf(
            CookingCategory.SIMPLE,
            CookingCategory.SIGNATURE,
            CookingCategory.BANQUET,
            CookingCategory.SECRET,
            CookingCategory.FREE,
            CookingCategory.MIRACLE,
            CookingCategory.MYSTERIOUS,
        ).mapNotNull { cat ->
            val ids = entries.filter { it.recipe.category == cat }.map { it.recipe.id }
            if (ids.isEmpty()) null else HandbookProgressGroup(
                id = cat.name,
                sectionKey = "category",
                title = stringResource(categoryLabelRes(cat)),
                itemIds = ids,
            )
        }
        val sections = buildList {
            if (quickGroups.isNotEmpty()) {
                add(HandbookProgressSection("quick", stringResource(R.string.hb_exp_progress_sec_quick), quickGroups))
            }
            if (applianceGroups.isNotEmpty()) {
                add(HandbookProgressSection("appliance", stringResource(R.string.hb_exp_progress_sec_by_appliance), applianceGroups))
            }
            if (categoryGroups.isNotEmpty()) {
                add(HandbookProgressSection("category", stringResource(R.string.hb_exp_progress_sec_by_category), categoryGroups))
            }
        }
        HandbookProgressSheet(
            title = stringResource(R.string.hb_exp_progress_sheet_recipe),
            allItemIds = allRecipeIds,
            collectedIds = collectionState.collectedIds,
            sections = sections,
            undoState = currentUndoState,
            onApplyBatch = ::applyProgressBatch,
            onUndoBatch = ::undoProgressBatch,
            onDismiss = { progressSheetOpen = false },
        )
    }

    if (showLevelDialog) {
        CookingLevelEditorDialog(
            initialLevel = collectionState.cookingLevel,
            onDismiss = { showLevelDialog = false },
            onSave = { nextLevel ->
                showLevelDialog = false
                uiScope.launch(Dispatchers.IO) {
                    effectiveCollectionStore.setCookingLevel(nextLevel)
                }
            },
        )
    }
}

@Composable
private fun RecipeCollectionProgressBar(
    collectedCount: Int,
    totalCount: Int,
    filteredCount: Int,
    cookingLevel: Int?,
    onOpenProgressSheet: () -> Unit,
    onEditCookingLevel: () -> Unit,
    modifier: Modifier = Modifier,
) {
    val scheme = MaterialTheme.colorScheme
    Row(
        modifier = modifier.fillMaxWidth(),
        horizontalArrangement = Arrangement.spacedBy(8.dp),
        verticalAlignment = Alignment.CenterVertically,
    ) {
        Surface(
            shape = RoundedCornerShape(999.dp),
            color = scheme.secondaryContainer.copy(alpha = 0.72f),
            border = BorderStroke(1.dp, scheme.outlineVariant),
            modifier = Modifier
                .clip(RoundedCornerShape(999.dp))
                .clickable(onClick = onOpenProgressSheet),
        ) {
            Row(
                modifier = Modifier.padding(horizontal = 12.dp, vertical = 6.dp),
                verticalAlignment = Alignment.CenterVertically,
                horizontalArrangement = Arrangement.spacedBy(6.dp),
            ) {
                Icon(
                    imageVector = Icons.Outlined.Check,
                    contentDescription = null,
                    tint = scheme.primary,
                    modifier = Modifier.size(14.dp),
                )
                Text(
                    text = stringResource(R.string.recipe_col_pill_fmt, collectedCount, totalCount),
                    style = MaterialTheme.typography.labelMedium.copy(
                        fontWeight = FontWeight.SemiBold,
                        fontFeatureSettings = "tnum",
                    ),
                    color = scheme.onSecondaryContainer,
                )
            }
        }

        Text(
            text = stringResource(R.string.recipe_workbench_count_fmt, filteredCount, totalCount),
            style = MaterialTheme.typography.labelSmall.copy(fontFeatureSettings = "tnum"),
            color = scheme.onSurfaceVariant,
        )

        Spacer(Modifier.weight(1f))

        Surface(
            shape = RoundedCornerShape(999.dp),
            color = scheme.surfaceContainerHigh,
            border = BorderStroke(1.dp, scheme.outlineVariant),
            modifier = Modifier
                .clip(RoundedCornerShape(999.dp))
                .clickable(onClick = onEditCookingLevel),
        ) {
            Row(
                modifier = Modifier.padding(horizontal = 12.dp, vertical = 6.dp),
                verticalAlignment = Alignment.CenterVertically,
                horizontalArrangement = Arrangement.spacedBy(5.dp),
            ) {
                Text(
                    text = stringResource(R.string.recipe_col_cooking_level_label),
                    style = MaterialTheme.typography.labelSmall,
                    color = scheme.onSurfaceVariant,
                )
                Text(
                    text = cookingLevel?.let { stringResource(R.string.recipe_col_cooking_level_fmt, it) }
                        ?: stringResource(R.string.recipe_col_cooking_level_unset),
                    style = MaterialTheme.typography.labelMedium.copy(
                        fontWeight = FontWeight.SemiBold,
                        fontFeatureSettings = "tnum",
                    ),
                    color = if (cookingLevel != null) scheme.primary else scheme.onSurfaceVariant,
                )
            }
        }
    }
}

@Composable
private fun CookingLevelEditorDialog(
    initialLevel: Int?,
    onDismiss: () -> Unit,
    onSave: (Int?) -> Unit,
) {
    var draft by remember(initialLevel) { mutableStateOf(initialLevel?.toString().orEmpty()) }
    val parsed = draft.trim().toIntOrNull()
    val valid = draft.isBlank() ||
        (parsed != null && parsed in RecipeCollectionState.MIN_COOKING_LEVEL..RecipeCollectionState.MAX_COOKING_LEVEL)

    AlertDialog(
        onDismissRequest = onDismiss,
        title = { Text(stringResource(R.string.recipe_col_cooking_level_dialog_title)) },
        text = {
            OutlinedTextField(
                value = draft,
                onValueChange = { raw -> draft = raw.filter { it.isDigit() }.take(2) },
                placeholder = { Text(stringResource(R.string.recipe_col_cooking_level_input_hint)) },
                singleLine = true,
                isError = !valid,
                keyboardOptions = KeyboardOptions(keyboardType = KeyboardType.Number),
                modifier = Modifier.fillMaxWidth(),
            )
        },
        confirmButton = {
            TextButton(
                onClick = { onSave(if (draft.isBlank()) null else parsed) },
                enabled = valid,
            ) {
                Text(stringResource(R.string.recipe_col_cooking_level_save))
            }
        },
        dismissButton = {
            Row(horizontalArrangement = Arrangement.spacedBy(4.dp)) {
                if (initialLevel != null) {
                    TextButton(onClick = { onSave(null) }) {
                        Text(stringResource(R.string.recipe_col_cooking_level_clear))
                    }
                }
                TextButton(onClick = onDismiss) {
                    Text(stringResource(R.string.recipe_col_cooking_level_cancel))
                }
            }
        },
    )
}

@Composable
private fun InventoryPlanActionBanner(
    craftableCount: Int,
    onGeneratePlan: () -> Unit,
    modifier: Modifier = Modifier,
) {
    val scheme = MaterialTheme.colorScheme
    Surface(
        modifier = modifier,
        shape = RoundedCornerShape(12.dp),
        color = scheme.secondaryContainer.copy(alpha = 0.55f),
        border = BorderStroke(1.dp, scheme.outlineVariant),
    ) {
        Row(
            modifier = Modifier
                .fillMaxWidth()
                .padding(horizontal = 12.dp, vertical = 8.dp),
            verticalAlignment = Alignment.CenterVertically,
            horizontalArrangement = Arrangement.spacedBy(8.dp),
        ) {
            Icon(
                imageVector = Icons.Outlined.AutoAwesome,
                contentDescription = null,
                tint = scheme.primary,
                modifier = Modifier.size(18.dp),
            )
            Text(
                text = stringResource(R.string.recipe_workbench_generate_plan_banner_fmt, craftableCount),
                style = MaterialTheme.typography.bodySmall,
                color = scheme.onSecondaryContainer,
                maxLines = 2,
                overflow = TextOverflow.Ellipsis,
                modifier = Modifier.weight(1f),
            )
            FilledTonalButton(
                onClick = onGeneratePlan,
                contentPadding = PaddingValues(horizontal = 12.dp, vertical = 6.dp),
            ) {
                Text(
                    text = stringResource(R.string.recipe_workbench_generate_plan_from_stock),
                    style = MaterialTheme.typography.labelMedium,
                    maxLines = 1,
                )
            }
        }
    }
}

@OptIn(ExperimentalLayoutApi::class)
@Composable
private fun RecipeSearchAndFilterPanel(
    entries: List<RecipeCatalogEntry>,
    filter: RecipeWorkbenchFilter,
    canUndoClear: Boolean,
    hasInventory: Boolean,
    onFilterChange: (RecipeWorkbenchFilter) -> Unit,
    onRemoveChip: (HandbookActiveFilterChip) -> Unit,
    onClearAll: () -> Unit,
    onUndoClear: () -> Unit,
    modifier: Modifier = Modifier,
) {
    var neighborSheetOpen by remember { mutableStateOf(false) }

    val qualityOptions = listOf(
        CookingQuality.GOLD,
        CookingQuality.PURPLE,
        CookingQuality.NORMAL,
    ).map { q ->
        HandbookFilterOption(
            value = q,
            label = stringResource(qualityLabelRes(q)),
            count = entries.count { it.recipe.quality == q },
        )
    }
    val applianceOptions = listOf(
        CookingAppliance.POT,
        CookingAppliance.OVEN,
        CookingAppliance.JUICER,
        CookingAppliance.ANY,
    ).map { app ->
        HandbookFilterOption(
            value = app,
            label = stringResource(applianceLabelRes(app)),
            count = entries.count { it.recipe.appliance == app },
        )
    }
    val categoryOptions = listOf(
        CookingCategory.SIMPLE,
        CookingCategory.SIGNATURE,
        CookingCategory.BANQUET,
        CookingCategory.SECRET,
        CookingCategory.FREE,
        CookingCategory.MIRACLE,
        CookingCategory.MYSTERIOUS,
    ).map { cat ->
        HandbookFilterOption(
            value = cat,
            label = stringResource(categoryLabelRes(cat)),
            count = entries.count { it.recipe.category == cat },
        )
    }
    val distinctTags = remember(entries) {
        entries.flatMap { it.recipe.tags }
            .filter { it.isNotBlank() }
            .groupingBy { it }
            .eachCount()
            .entries
            .sortedByDescending { it.value }
            .map { it.key to it.value }
    }
    val tagOptions = distinctTags.map { (rawTag, count) ->
        val labelRes = recipeTagLabelRes(rawTag)
        HandbookFilterOption(
            value = rawTag,
            label = if (labelRes != null) stringResource(labelRes) else rawTag,
            count = count,
        )
    }
    val neighborIds = remember(entries) {
        entries.flatMap { it.detail?.giftReactions.orEmpty().map { r -> r.neighborId } }
            .filter { it.isNotBlank() }
            .distinct()
            .sorted()
    }
    val neighborPairs = neighborIds.map { id ->
        val resId = neighborNameRes(id)
        id to (if (resId != null) stringResource(resId) else id)
    }
    val activeChips = buildRecipeActiveFilterChips(filter, neighborPairs.toMap())

    Column(
        modifier = modifier.padding(horizontal = 12.dp, vertical = 6.dp),
        verticalArrangement = Arrangement.spacedBy(6.dp),
    ) {
        OutlinedTextField(
            value = filter.query,
            onValueChange = { onFilterChange(filter.copy(query = it)) },
            placeholder = {
                Text(
                    text = stringResource(R.string.recipe_workbench_search_placeholder),
                    maxLines = 1,
                    overflow = TextOverflow.Ellipsis,
                )
            },
            leadingIcon = { Icon(Icons.Outlined.Search, null, Modifier.size(18.dp)) },
            trailingIcon = if (filter.query.isNotEmpty()) {
                {
                    IconButton(onClick = { onFilterChange(filter.copy(query = "")) }) {
                        Icon(Icons.Outlined.Close, stringResource(R.string.recipe_workbench_clear_search), Modifier.size(18.dp))
                    }
                }
            } else {
                null
            },
            singleLine = true,
            shape = RoundedCornerShape(12.dp),
            modifier = Modifier.fillMaxWidth(),
        )

        // 收集态与快捷开关单独一行（对齐上游 PR #1897）
        FilterChipStrip(label = stringResource(R.string.recipe_col_progress_title)) {
            listOf(
                RecipeCollectionFilter.ALL to R.string.recipe_col_filter_all,
                RecipeCollectionFilter.COLLECTED to R.string.recipe_col_filter_collected,
                RecipeCollectionFilter.UNCOLLECTED to R.string.recipe_col_filter_uncollected,
            ).forEach { (cf, res) ->
                FilterChip(
                    selected = filter.collectionFilter == cf,
                    onClick = { onFilterChange(filter.copy(collectionFilter = cf)) },
                    label = { Text(stringResource(res)) },
                )
            }
            FilterChip(
                selected = filter.zeroRareOnly,
                onClick = { onFilterChange(filter.copy(zeroRareOnly = !filter.zeroRareOnly)) },
                leadingIcon = { Icon(Icons.Outlined.Eco, null, Modifier.size(15.dp)) },
                label = { Text(stringResource(R.string.recipe_workbench_zero_rare_only)) },
            )
            FilterChip(
                selected = filter.stapleOnly,
                onClick = { onFilterChange(filter.copy(stapleOnly = !filter.stapleOnly)) },
                label = { Text(stringResource(R.string.recipe_col_filter_staple)) },
            )
            if (hasInventory) {
                FilterChip(
                    selected = filter.craftableOnly,
                    onClick = { onFilterChange(filter.copy(craftableOnly = !filter.craftableOnly)) },
                    label = { Text(stringResource(R.string.recipe_workbench_craftable_only)) },
                )
            }
        }

        // PR #1897 统一多选/反选下拉行：品质首位 + 厨具 + 菜式 + 风味标签 + 多友邻送礼 + 排序
        FlowRow(
            modifier = Modifier.fillMaxWidth(),
            horizontalArrangement = Arrangement.spacedBy(6.dp),
            verticalArrangement = Arrangement.spacedBy(6.dp),
        ) {
            HandbookMultiFilterSelector(
                title = stringResource(R.string.hb_exp_filter_quality),
                options = qualityOptions,
                selection = filter.effectiveQualities,
                onSelectionChange = { sel ->
                    onFilterChange(filter.copy(quality = null, qualitySelection = sel))
                },
            )
            HandbookMultiFilterSelector(
                title = stringResource(R.string.hb_exp_filter_appliance),
                options = applianceOptions,
                selection = filter.effectiveAppliances,
                onSelectionChange = { sel ->
                    onFilterChange(filter.copy(appliance = null, applianceSelection = sel))
                },
            )
            HandbookMultiFilterSelector(
                title = stringResource(R.string.hb_exp_filter_category),
                options = categoryOptions,
                selection = filter.effectiveCategories,
                onSelectionChange = { sel ->
                    onFilterChange(filter.copy(category = null, categorySelection = sel))
                },
            )
            if (tagOptions.isNotEmpty()) {
                HandbookMultiFilterSelector(
                    title = stringResource(R.string.hb_exp_filter_tag),
                    options = tagOptions,
                    selection = filter.tagSelection,
                    onSelectionChange = { sel -> onFilterChange(filter.copy(tagSelection = sel)) },
                )
            }
            if (neighborPairs.isNotEmpty()) {
                MaaChoiceChip(
                    label = if (filter.neighborGiftFilter.isActive) {
                        stringResource(
                            R.string.hb_exp_filter_neighbor_gifts_count_fmt,
                            filter.neighborGiftFilter.activeCriteria.size,
                        )
                    } else {
                        stringResource(R.string.hb_exp_filter_neighbor_gifts)
                    },
                    selected = filter.neighborGiftFilter.isActive,
                    leading = { Icon(Icons.Outlined.Groups, null, Modifier.size(15.dp)) },
                    onClick = { neighborSheetOpen = true },
                )
            }
        }

        // 排序快捷行
        Row(
            modifier = Modifier
                .fillMaxWidth()
                .horizontalScroll(rememberScrollState()),
            horizontalArrangement = Arrangement.spacedBy(6.dp),
            verticalAlignment = Alignment.CenterVertically,
        ) {
            listOf(
                RecipeSortOrder.STAMINA_DESC to R.string.recipe_workbench_sort_stamina_desc,
                RecipeSortOrder.EFFICIENCY_DESC to R.string.recipe_workbench_sort_efficiency_desc,
                RecipeSortOrder.PROFIT_DESC to R.string.recipe_workbench_sort_profit_desc,
            ).forEach { (mode, labelRes) ->
                val active = filter.sortOrder == mode
                FilterChip(
                    selected = active,
                    onClick = {
                        onFilterChange(filter.copy(sortOrder = if (active) RecipeSortOrder.DEFAULT else mode))
                    },
                    leadingIcon = { Icon(Icons.Outlined.Sort, null, Modifier.size(15.dp)) },
                    label = { Text(stringResource(labelRes)) },
                )
            }
        }

        // 已生效条件芯片条（逐项 × 移除 + 清空原位撤销）
        HandbookActiveFilterChipsBar(
            chips = activeChips,
            canUndoClear = canUndoClear,
            onRemoveChip = onRemoveChip,
            onClearAll = onClearAll,
            onUndoClear = onUndoClear,
        )
    }

    if (neighborSheetOpen) {
        RecipeNeighborGiftFilterSheet(
            neighbors = neighborPairs,
            filter = filter.neighborGiftFilter,
            onCombinatorChange = { comb ->
                onFilterChange(filter.copy(neighborGiftFilter = filter.neighborGiftFilter.copy(combinator = comb)))
            },
            onToggleReaction = { nbId, reaction, exclude ->
                onFilterChange(
                    filter.copy(
                        neighborGiftFilter = filter.neighborGiftFilter.toggleReaction(nbId, reaction, exclude),
                    ),
                )
            },
            onClear = { onFilterChange(filter.copy(neighborGiftFilter = MultiNeighborGiftFilter.EMPTY)) },
            onDismiss = { neighborSheetOpen = false },
        )
    }
}

@Composable
private fun buildRecipeActiveFilterChips(
    filter: RecipeWorkbenchFilter,
    neighborLabelMap: Map<String, String>,
): List<HandbookActiveFilterChip> {
    val chips = ArrayList<HandbookActiveFilterChip>()
    if (filter.query.isNotBlank()) {
        chips += HandbookActiveFilterChip(
            RECIPE_CHIP_QUERY,
            filter.query,
            stringResource(R.string.hb_exp_chip_query_fmt, filter.query.trim()),
        )
    }
    if (filter.collectionFilter != RecipeCollectionFilter.ALL) {
        val label = stringResource(
            if (filter.collectionFilter == RecipeCollectionFilter.COLLECTED) {
                R.string.recipe_col_filter_collected
            } else {
                R.string.recipe_col_filter_uncollected
            },
        )
        chips += HandbookActiveFilterChip(RECIPE_CHIP_COLLECTION, filter.collectionFilter.name, label)
    }
    if (filter.zeroRareOnly) {
        chips += HandbookActiveFilterChip(
            RECIPE_CHIP_ZERO_RARE,
            "zeroRare",
            stringResource(R.string.recipe_workbench_zero_rare_only),
        )
    }
    if (filter.stapleOnly) {
        chips += HandbookActiveFilterChip(
            RECIPE_CHIP_STAPLE,
            "staple",
            stringResource(R.string.recipe_col_filter_staple),
        )
    }
    if (filter.craftableOnly) {
        chips += HandbookActiveFilterChip(
            RECIPE_CHIP_CRAFTABLE,
            "craftable",
            stringResource(R.string.recipe_workbench_craftable_only),
        )
    }
    filter.effectiveQualities.included.forEach { q ->
        chips += HandbookActiveFilterChip(RECIPE_CHIP_QUALITY, q.name, stringResource(qualityLabelRes(q)))
    }
    filter.effectiveQualities.excluded.forEach { q ->
        chips += HandbookActiveFilterChip(
            RECIPE_CHIP_QUALITY,
            q.name,
            stringResource(R.string.hb_exp_chip_exclude_fmt, stringResource(qualityLabelRes(q))),
            excluded = true,
        )
    }
    filter.effectiveAppliances.included.forEach { a ->
        chips += HandbookActiveFilterChip(RECIPE_CHIP_APPLIANCE, a.name, stringResource(applianceLabelRes(a)))
    }
    filter.effectiveAppliances.excluded.forEach { a ->
        chips += HandbookActiveFilterChip(
            RECIPE_CHIP_APPLIANCE,
            a.name,
            stringResource(R.string.hb_exp_chip_exclude_fmt, stringResource(applianceLabelRes(a))),
            excluded = true,
        )
    }
    filter.effectiveCategories.included.forEach { c ->
        chips += HandbookActiveFilterChip(RECIPE_CHIP_CATEGORY, c.name, stringResource(categoryLabelRes(c)))
    }
    filter.effectiveCategories.excluded.forEach { c ->
        chips += HandbookActiveFilterChip(
            RECIPE_CHIP_CATEGORY,
            c.name,
            stringResource(R.string.hb_exp_chip_exclude_fmt, stringResource(categoryLabelRes(c))),
            excluded = true,
        )
    }
    filter.tagSelection.included.forEach { tag ->
        val label = recipeTagLabelRes(tag)?.let { stringResource(it) } ?: tag
        chips += HandbookActiveFilterChip(RECIPE_CHIP_TAG, tag, label)
    }
    filter.tagSelection.excluded.forEach { tag ->
        val label = recipeTagLabelRes(tag)?.let { stringResource(it) } ?: tag
        chips += HandbookActiveFilterChip(
            RECIPE_CHIP_TAG,
            tag,
            stringResource(R.string.hb_exp_chip_exclude_fmt, label),
            excluded = true,
        )
    }
    filter.neighborGiftFilter.activeCriteria.forEach { criterion ->
        val name = neighborLabelMap[criterion.neighborId] ?: criterion.neighborId
        val reactionParts = buildList {
            criterion.includeReactions.forEach { add(recipeReactionLabel(it)) }
            criterion.excludeReactions.forEach {
                add(stringResource(R.string.hb_exp_chip_exclude_fmt, recipeReactionLabel(it)))
            }
        }
        chips += HandbookActiveFilterChip(
            groupKey = RECIPE_CHIP_NEIGHBOR,
            itemKey = criterion.neighborId,
            label = stringResource(R.string.hb_exp_chip_neighbor_fmt, name, reactionParts.joinToString("/")),
            excluded = criterion.includeReactions.isEmpty() && criterion.excludeReactions.isNotEmpty(),
        )
    }
    if (filter.sortOrder != RecipeSortOrder.DEFAULT) {
        val sortLabel = when (filter.sortOrder) {
            RecipeSortOrder.STAMINA_DESC -> stringResource(R.string.recipe_workbench_sort_stamina_desc)
            RecipeSortOrder.EFFICIENCY_DESC -> stringResource(R.string.recipe_workbench_sort_efficiency_desc)
            RecipeSortOrder.PROFIT_DESC -> stringResource(R.string.recipe_workbench_sort_profit_desc)
            RecipeSortOrder.DEFAULT -> ""
        }
        if (sortLabel.isNotEmpty()) {
            chips += HandbookActiveFilterChip(RECIPE_CHIP_SORT, filter.sortOrder.name, sortLabel)
        }
    }
    return chips
}

@Composable
private fun recipeReactionLabel(reaction: GiftReaction): String = when (reaction) {
    GiftReaction.LOVE -> stringResource(R.string.hb_exp_reaction_love)
    GiftReaction.LIKE -> stringResource(R.string.hb_exp_reaction_like)
    GiftReaction.DISLIKE -> stringResource(R.string.hb_exp_reaction_dislike)
}

@OptIn(ExperimentalLayoutApi::class)
@Composable
private fun RecipeNeighborGiftFilterSheet(
    neighbors: List<Pair<String, String>>,
    filter: MultiNeighborGiftFilter,
    onCombinatorChange: (MultiNeighborCombinator) -> Unit,
    onToggleReaction: (String, GiftReaction, Boolean) -> Unit,
    onClear: () -> Unit,
    onDismiss: () -> Unit,
) {
    val scheme = MaterialTheme.colorScheme
    MaaModalSheet(onDismiss = onDismiss) { contentModifier ->
        Column(
            modifier = contentModifier,
            verticalArrangement = Arrangement.spacedBy(MaaDesignTokens.Spacing.sm),
        ) {
            MaaSheetHeader(
                title = stringResource(R.string.hb_exp_neighbor_sheet_title),
                onClose = onDismiss,
            )
            Text(
                text = stringResource(R.string.hb_exp_neighbor_sheet_hint),
                style = MaterialTheme.typography.bodySmall,
                color = scheme.onSurfaceVariant,
            )
            Row(
                modifier = Modifier.fillMaxWidth(),
                horizontalArrangement = Arrangement.spacedBy(6.dp),
                verticalAlignment = Alignment.CenterVertically,
            ) {
                MaaChoiceChip(
                    label = stringResource(R.string.hb_exp_neighbor_combinator_any),
                    selected = filter.combinator == MultiNeighborCombinator.ANY,
                    onClick = { onCombinatorChange(MultiNeighborCombinator.ANY) },
                )
                MaaChoiceChip(
                    label = stringResource(R.string.hb_exp_neighbor_combinator_all),
                    selected = filter.combinator == MultiNeighborCombinator.ALL,
                    onClick = { onCombinatorChange(MultiNeighborCombinator.ALL) },
                )
                Spacer(Modifier.weight(1f))
                TextButton(onClick = onClear, enabled = filter.isActive) {
                    Text(stringResource(R.string.hb_exp_neighbor_clear))
                }
            }
            HorizontalDivider()
            Column(
                modifier = Modifier
                    .weight(1f)
                    .fillMaxWidth()
                    .verticalScroll(rememberScrollState()),
                verticalArrangement = Arrangement.spacedBy(8.dp),
            ) {
                neighbors.forEach { (nbId, nbName) ->
                    val criterion = filter.criterionOf(nbId)
                    Surface(
                        shape = RoundedCornerShape(10.dp),
                        color = scheme.surfaceContainerLowest,
                        border = BorderStroke(MaaDesignTokens.Separator.thickness, scheme.outlineVariant),
                        modifier = Modifier.fillMaxWidth(),
                    ) {
                        Column(
                            modifier = Modifier
                                .fillMaxWidth()
                                .padding(horizontal = 12.dp, vertical = 8.dp),
                            verticalArrangement = Arrangement.spacedBy(6.dp),
                        ) {
                            Text(
                                text = nbName,
                                style = MaterialTheme.typography.titleSmall,
                                fontWeight = FontWeight.SemiBold,
                            )
                            FlowRow(
                                horizontalArrangement = Arrangement.spacedBy(6.dp),
                                verticalArrangement = Arrangement.spacedBy(6.dp),
                            ) {
                                GiftReaction.entries.forEach { reaction ->
                                    val inc = criterion != null && reaction in criterion.includeReactions
                                    val exc = criterion != null && reaction in criterion.excludeReactions
                                    val rLabel = recipeReactionLabel(reaction)
                                    MaaChoiceChip(
                                        label = rLabel,
                                        selected = inc,
                                        onClick = { onToggleReaction(nbId, reaction, false) },
                                    )
                                    MaaChoiceChip(
                                        label = stringResource(R.string.hb_exp_chip_exclude_fmt, rLabel),
                                        selected = exc,
                                        leading = if (exc) {
                                            { Icon(Icons.Outlined.Block, null, Modifier.size(13.dp)) }
                                        } else {
                                            null
                                        },
                                        onClick = { onToggleReaction(nbId, reaction, true) },
                                    )
                                }
                            }
                        }
                    }
                }
            }
            MaaButton(
                onClick = onDismiss,
                modifier = Modifier.fillMaxWidth(),
            ) {
                Text(stringResource(R.string.creature_wb_done))
            }
        }
    }
}

@Composable
private fun FilterChipStrip(
    label: String,
    content: @Composable () -> Unit,
) {
    Row(
        modifier = Modifier.fillMaxWidth().horizontalScroll(rememberScrollState()),
        verticalAlignment = Alignment.CenterVertically,
        horizontalArrangement = Arrangement.spacedBy(6.dp),
    ) {
        Text(
            text = label,
            style = MaterialTheme.typography.labelSmall,
            color = MaterialTheme.colorScheme.onSurfaceVariant,
            fontWeight = FontWeight.Medium,
            modifier = Modifier.padding(end = 2.dp),
        )
        content()
    }
}

@Composable
private fun RecipeGridCard(
    entry: RecipeCatalogEntry,
    collected: Boolean,
    onToggleCollected: () -> Unit,
    onClick: () -> Unit,
    modifier: Modifier = Modifier,
) {
    val recipe = entry.recipe
    val scheme = MaterialTheme.colorScheme
    val qualityAccent = recipeQualityAccentColor(recipe.quality)
    val cardBorderColor = if (recipe.quality == CookingQuality.NORMAL) {
        scheme.outlineVariant
    } else {
        qualityAccent.copy(alpha = 0.55f)
    }

    Card(
        modifier = modifier.fillMaxWidth().clip(RoundedCornerShape(14.dp)).clickable(onClick = onClick),
        shape = RoundedCornerShape(14.dp),
        colors = CardDefaults.cardColors(containerColor = scheme.surfaceContainerLow),
        border = BorderStroke(1.dp, cardBorderColor),
    ) {
        Column(
            modifier = Modifier.fillMaxWidth().padding(10.dp),
            verticalArrangement = Arrangement.spacedBy(7.dp),
        ) {
            Row(
                modifier = Modifier.fillMaxWidth(),
                horizontalArrangement = Arrangement.spacedBy(9.dp),
                verticalAlignment = Alignment.CenterVertically,
            ) {
                // PR #1902：点击菜品图标直接切换图鉴收集态，不打开详情弹窗且保留解锁/熟练度记录
                Box(
                    modifier = Modifier
                        .clip(RoundedCornerShape(12.dp))
                        .clickable(
                            onClickLabel = stringResource(R.string.recipe_col_toggle_cd),
                            onClick = onToggleCollected,
                        ),
                ) {
                    RecipeFramedIcon(
                        itemName = recipe.name,
                        quality = recipe.quality,
                        sizeDp = 48,
                        modifier = if (collected) Modifier else Modifier.alpha(0.68f),
                    )
                    if (collected) {
                        Box(
                            modifier = Modifier
                                .align(Alignment.BottomEnd)
                                .size(18.dp)
                                .clip(CircleShape)
                                .background(scheme.primary)
                                .border(1.5.dp, scheme.surface, CircleShape),
                            contentAlignment = Alignment.Center,
                        ) {
                            Icon(
                                imageVector = Icons.Outlined.Check,
                                contentDescription = stringResource(R.string.recipe_col_status_collected),
                                tint = scheme.onPrimary,
                                modifier = Modifier.size(11.dp),
                            )
                        }
                    }
                }
                Column(modifier = Modifier.weight(1f), verticalArrangement = Arrangement.spacedBy(3.dp)) {
                    Text(
                        text = recipe.name,
                        style = MaterialTheme.typography.titleSmall,
                        fontWeight = FontWeight.SemiBold,
                        color = scheme.onSurface,
                        maxLines = 2,
                        overflow = TextOverflow.Ellipsis,
                    )
                    Row(verticalAlignment = Alignment.CenterVertically, horizontalArrangement = Arrangement.spacedBy(3.dp)) {
                        Icon(Icons.Outlined.Bolt, null, tint = scheme.primary, modifier = Modifier.size(14.dp))
                        Text(
                            text = stringResource(R.string.recipe_workbench_stamina_short_fmt, recipe.stamina),
                            style = MaterialTheme.typography.labelSmall.copy(
                                fontWeight = FontWeight.SemiBold,
                                fontFeatureSettings = "tnum",
                            ),
                            color = scheme.primary,
                            maxLines = 1,
                        )
                    }
                }
            }

            Row(
                modifier = Modifier.fillMaxWidth().horizontalScroll(rememberScrollState()),
                horizontalArrangement = Arrangement.spacedBy(4.dp),
                verticalAlignment = Alignment.CenterVertically,
            ) {
                RecipeTinyPill(stringResource(applianceLabelRes(recipe.appliance)), scheme.surfaceContainerHigh, scheme.onSurfaceVariant)
                RecipeTinyPill(stringResource(categoryLabelRes(recipe.category)), scheme.surfaceContainerHigh, scheme.onSurfaceVariant)
                if (recipe.quality != CookingQuality.NORMAL) {
                    RecipeTinyPill(stringResource(qualityLabelRes(recipe.quality)), qualityAccent.copy(alpha = 0.16f), qualityAccent)
                }
                recipe.tags.forEach { tag ->
                    val labelRes = recipeTagLabelRes(tag)
                    val tagText = if (labelRes != null) stringResource(labelRes) else tag
                    val isStaple = tag == RECIPE_TAG_STAPLE
                    RecipeTinyPill(
                        text = tagText,
                        containerColor = if (isStaple) scheme.secondaryContainer else scheme.surfaceContainerHigh,
                        contentColor = if (isStaple) scheme.onSecondaryContainer else scheme.onSurfaceVariant,
                    )
                }
            }

            if (recipe.buffLabel.isNotBlank()) {
                Surface(shape = RoundedCornerShape(6.dp), color = scheme.tertiaryContainer.copy(alpha = 0.72f)) {
                    Row(
                        modifier = Modifier.padding(horizontal = 6.dp, vertical = 2.dp),
                        verticalAlignment = Alignment.CenterVertically,
                        horizontalArrangement = Arrangement.spacedBy(3.dp),
                    ) {
                        Icon(Icons.Outlined.AutoAwesome, null, tint = scheme.onTertiaryContainer, modifier = Modifier.size(12.dp))
                        Text(
                            text = recipe.buffLabel,
                            style = MaterialTheme.typography.labelSmall,
                            color = scheme.onTertiaryContainer,
                            maxLines = 1,
                            overflow = TextOverflow.Ellipsis,
                        )
                    }
                }
            }

            if (recipe.ingredients.isNotEmpty()) {
                Row(
                    modifier = Modifier.fillMaxWidth(),
                    horizontalArrangement = Arrangement.spacedBy(4.dp),
                    verticalAlignment = Alignment.CenterVertically,
                ) {
                    recipe.ingredients.forEachIndexed { idx, slot ->
                        val slotQuality = CookingQuality.fromRaw(slot.quality)
                        val iconName = resolveSlotIconName(slot, entry.slotCandidates.getOrNull(idx).orEmpty())
                        val slotBorder = if (slotQuality == CookingQuality.NORMAL) {
                            scheme.outlineVariant
                        } else {
                            recipeQualityAccentColor(slotQuality).copy(alpha = 0.7f)
                        }
                        Box(
                            modifier = Modifier
                                .size(24.dp)
                                .clip(RoundedCornerShape(6.dp))
                                .background(scheme.surfaceContainerHighest)
                                .border(0.75.dp, slotBorder, RoundedCornerShape(6.dp)),
                            contentAlignment = Alignment.Center,
                        ) {
                            HandbookItemIcon(itemName = iconName, size = 20.dp, contentDescription = slot.label) {
                                Icon(Icons.Outlined.RestaurantMenu, null, tint = scheme.onSurfaceVariant, modifier = Modifier.size(12.dp))
                            }
                        }
                    }
                    Spacer(Modifier.width(2.dp))
                    Text(
                        text = recipe.ingredients.joinToString(" + ") { it.label },
                        style = MaterialTheme.typography.labelSmall,
                        color = scheme.onSurfaceVariant,
                        maxLines = 1,
                        overflow = TextOverflow.Ellipsis,
                        modifier = Modifier.weight(1f),
                    )
                }
            } else {
                Text(
                    text = stringResource(R.string.recipe_workbench_no_fixed_ingredients),
                    style = MaterialTheme.typography.labelSmall,
                    color = scheme.onSurfaceVariant,
                    maxLines = 1,
                    overflow = TextOverflow.Ellipsis,
                )
            }

            // PR #1633：卡片底部展示最低材料价、性价比（力气/碎钱）、卖出收益与背包可做份数
            val vm = entry.valueMetrics
            val craftable = entry.craftableDishes
            if (vm != null || (craftable != null && craftable > 0)) {
                Row(
                    modifier = Modifier.fillMaxWidth(),
                    horizontalArrangement = Arrangement.spacedBy(5.dp),
                    verticalAlignment = Alignment.CenterVertically,
                ) {
                    if (vm != null) {
                        Text(
                            text = stringResource(R.string.recipe_workbench_value_cost_fmt, vm.cheapestCost),
                            style = MaterialTheme.typography.labelSmall.copy(fontFeatureSettings = "tnum"),
                            color = scheme.onSurfaceVariant,
                            maxLines = 1,
                        )
                        vm.staminaPerCoin?.let { eff ->
                            Text(
                                text = stringResource(R.string.recipe_workbench_value_eff_fmt, eff),
                                style = MaterialTheme.typography.labelSmall.copy(fontFeatureSettings = "tnum"),
                                color = scheme.onSurfaceVariant,
                                maxLines = 1,
                            )
                        }
                        Text(
                            text = stringResource(
                                R.string.recipe_workbench_value_profit_fmt,
                                formatSignedCoins(vm.cookingProfit),
                            ),
                            style = MaterialTheme.typography.labelSmall.copy(
                                fontWeight = FontWeight.SemiBold,
                                fontFeatureSettings = "tnum",
                            ),
                            color = if (vm.cookingProfit >= 0) scheme.primary else scheme.error,
                            maxLines = 1,
                        )
                    }
                    if (craftable != null && craftable > 0) {
                        Spacer(Modifier.weight(1f))
                        RecipeTinyPill(
                            text = stringResource(R.string.recipe_workbench_craftable_badge_fmt, craftable),
                            containerColor = scheme.primaryContainer,
                            contentColor = scheme.onPrimaryContainer,
                        )
                    }
                }
            }
        }
    }
}

/** 带品质描边与优雅降级图标的菜品/食材图标容器（卡片 48.dp、详情头 56.dp、槽位 28.dp 共用）。 */
@Composable
internal fun RecipeFramedIcon(
    itemName: String,
    quality: CookingQuality,
    sizeDp: Int,
    modifier: Modifier = Modifier,
) {
    val scheme = MaterialTheme.colorScheme
    val borderColor = recipeQualityAccentColor(quality)
    val shape = RoundedCornerShape(if (sizeDp >= 48) 12.dp else 8.dp)
    val borderWidth = if (quality == CookingQuality.NORMAL) 1.dp else 1.75.dp

    Box(
        modifier = modifier
            .size((sizeDp + 6).dp)
            .clip(shape)
            .background(if (quality == CookingQuality.NORMAL) scheme.surfaceContainerHighest else borderColor.copy(alpha = 0.12f))
            .border(borderWidth, borderColor.copy(alpha = if (quality == CookingQuality.NORMAL) 0.55f else 0.9f), shape),
        contentAlignment = Alignment.Center,
    ) {
        HandbookItemIcon(itemName = itemName, size = sizeDp.dp, contentDescription = itemName) {
            Icon(
                imageVector = Icons.Outlined.RestaurantMenu,
                contentDescription = null,
                tint = scheme.onSurfaceVariant,
                modifier = Modifier.size((sizeDp / 2).coerceAtLeast(14).dp),
            )
        }
    }
}

@Composable
internal fun RecipeTinyPill(
    text: String,
    containerColor: Color,
    contentColor: Color,
    modifier: Modifier = Modifier,
) {
    Surface(modifier = modifier, shape = RoundedCornerShape(6.dp), color = containerColor) {
        Text(
            text = text,
            style = MaterialTheme.typography.labelSmall,
            color = contentColor,
            maxLines = 1,
            overflow = TextOverflow.Ellipsis,
            modifier = Modifier.padding(horizontal = 6.dp, vertical = 2.dp),
        )
    }
}

/** 适配亮/暗/纯黑主题的品质强调色（普通中性、紫品紫罗兰、金品琥珀金）。 */
@Composable
internal fun recipeQualityAccentColor(quality: CookingQuality): Color {
    val isDark = MaterialTheme.colorScheme.surface.luminance() < 0.5f
    return when (quality) {
        CookingQuality.NORMAL -> MaterialTheme.colorScheme.outline
        CookingQuality.PURPLE -> if (isDark) Color(0xFFC084FC) else Color(0xFF7E22CE)
        CookingQuality.GOLD -> if (isDark) Color(0xFFFBBF24) else Color(0xFFB45309)
    }
}

/** 菜谱工作台向当前激活方案的 `Cooking_Plan` 写入单道菜谱的纯函数结果。 */
internal sealed interface CookingPlanMutationResult {
    data class Updated(
        val serialized: String,
        val document: CookingPlanDocument,
        val entry: CookingPlanEntry,
        val addedNew: Boolean,
    ) : CookingPlanMutationResult

    data class LimitReached(val maxEntries: Int) : CookingPlanMutationResult
}

/** 根据当前背包可做份数推导一键加入规划的默认轮数（无库存信息时回退 1 轮，有库存时按每轮 5 份上限 3 轮）。 */
internal fun computeDefaultAddRounds(craftableDishes: Int?, batchSize: Int = 5): Int {
    val craftable = craftableDishes ?: return 1
    if (craftable <= 0) return 1
    val safeBatch = batchSize.coerceAtLeast(1)
    val desiredDishes = minOf(craftable, safeBatch * 3)
    return ceil(desiredDishes.toDouble() / safeBatch.toDouble()).toInt().coerceIn(1, MAX_COOKING_PLAN_ROUNDS)
}

/**
 * 将单道 [recipe] 加入或累加至既有 `Cooking_Plan` 字符串，复用 [CookingPlanner] 解析/序列化真源，
 * 保留文档内原有策略字段（`maxStars` / `reserves` / `ingredientGroups` / `exploreUnmastered` 等）。
 */
internal fun addRecipeToCookingPlanDocument(
    rawPlan: String?,
    recipe: CookingRecipe,
    roundsToAdd: Int = 1,
): CookingPlanMutationResult {
    val safeDelta = roundsToAdd.coerceIn(1, MAX_COOKING_PLAN_ROUNDS)
    val existingDoc = CookingPlanner.parsePlanDocument(rawPlan)
    val entries = existingDoc.entries.toMutableList()
    val idx = entries.indexOfFirst { it.recipeId == recipe.id || it.recipeName == recipe.name }
    if (idx >= 0) {
        val current = entries[idx]
        val isUnlimited = current.unlimited || current.rounds == COOKING_UNLIMITED_PORTIONS
        val updatedEntry = if (isUnlimited) {
            current
        } else {
            current.copy(rounds = (current.rounds + safeDelta).coerceAtMost(MAX_COOKING_PLAN_ROUNDS))
        }
        entries[idx] = updatedEntry
        val updatedDoc = existingDoc.copy(entries = entries)
        return CookingPlanMutationResult.Updated(
            serialized = CookingPlanner.serializePlanDocument(updatedDoc),
            document = updatedDoc,
            entry = updatedEntry,
            addedNew = false,
        )
    }
    if (entries.size >= MAX_COOKING_PLAN_ENTRIES) {
        return CookingPlanMutationResult.LimitReached(MAX_COOKING_PLAN_ENTRIES)
    }
    val addedEntry = CookingPlanEntry(
        recipeId = recipe.id,
        appliance = recipe.appliance,
        rounds = safeDelta,
        recipeName = recipe.name,
        category = recipe.category.id,
    )
    entries.add(addedEntry)
    val updatedDoc = existingDoc.copy(entries = entries)
    return CookingPlanMutationResult.Updated(
        serialized = CookingPlanner.serializePlanDocument(updatedDoc),
        document = updatedDoc,
        entry = addedEntry,
        addedNew = true,
    )
}

/**
 * 基于工作台已计算的库存可做条目与可用库存映射，模拟逐槽扣减生成多菜谱做菜规划。
 * 复用 [CookingIngredientPolicy]（含螃蟹防误烧护栏与榨汁机禁鱼/禁蟹规则），
 * 并在同时含 ID 与中文名键的 [usableInventory] 中成对扣减避免同一食材被双计。
 */
internal fun buildInventoryCookingPlanDocument(
    entries: List<RecipeCatalogEntry>,
    usableInventory: Map<String, Int>,
    crabGuardEnabled: Boolean,
    existingPlanRaw: String? = null,
    maxEntries: Int = 6,
    batchSize: Int = 5,
): CookingPlanDocument? {
    val safeMaxEntries = maxEntries.coerceIn(1, MAX_COOKING_PLAN_ENTRIES)
    val safeBatch = batchSize.coerceAtLeast(1)
    val remainingStock = usableInventory.mapValues { it.value.coerceAtLeast(0) }.toMutableMap()
    if (remainingStock.values.none { it > 0 }) return null

    val candidates = entries.filter { it.recipe.ingredients.isNotEmpty() && (it.craftableDishes ?: 0) > 0 }
    if (candidates.isEmpty()) return null

    val chosen = ArrayList<CookingPlanEntry>()
    val chosenIds = HashSet<String>()
    for (entry in candidates) {
        if (chosen.size >= safeMaxEntries) break
        val recipe = entry.recipe
        if (!chosenIds.add(recipe.id)) continue

        val dishesToMake = consumeCraftableDishesFromStock(
            recipe = recipe,
            slotCandidates = entry.slotCandidates,
            remainingStock = remainingStock,
            crabGuardEnabled = crabGuardEnabled,
            maxDishes = safeBatch * 3,
        )

        if (dishesToMake > 0) {
            val rounds = ceil(dishesToMake.toDouble() / safeBatch.toDouble()).toInt()
                .coerceIn(1, MAX_COOKING_PLAN_ROUNDS)
            chosen.add(
                CookingPlanEntry(
                    recipeId = recipe.id,
                    appliance = recipe.appliance,
                    rounds = rounds,
                    recipeName = recipe.name,
                    category = recipe.category.id,
                ),
            )
        }
    }
    if (chosen.isEmpty()) return null
    val base = CookingPlanner.parsePlanDocument(existingPlanRaw)
    return base.copy(entries = chosen)
}

/** 将新生成的 [applied] 文档合并写回既有 `Cooking_Plan`（保留原计划级选项），统一走 [CookingPlanner.serializePlanDocument]。 */
internal fun mergeAppliedCookingPlanDocument(
    existingPlanRaw: String?,
    applied: CookingPlanDocument,
): String {
    if (applied.entries.isEmpty()) return ""
    val existing = CookingPlanner.parsePlanDocument(existingPlanRaw)
    val merged = existing.copy(
        entries = applied.entries.take(MAX_COOKING_PLAN_ENTRIES),
        reserves = applied.reserves.ifEmpty { existing.reserves },
        ingredientGroups = applied.ingredientGroups.ifEmpty { existing.ingredientGroups },
    )
    return CookingPlanner.serializePlanDocument(merged)
}
