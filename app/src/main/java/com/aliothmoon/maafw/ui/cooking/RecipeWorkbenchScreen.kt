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
import androidx.compose.material.icons.Icons
import androidx.compose.material.icons.automirrored.filled.ArrowBack
import androidx.compose.material.icons.outlined.AutoAwesome
import androidx.compose.material.icons.outlined.Bolt
import androidx.compose.material.icons.outlined.Check
import androidx.compose.material.icons.outlined.Close
import androidx.compose.material.icons.outlined.Eco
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
import androidx.compose.material3.Icon
import androidx.compose.material3.IconButton
import androidx.compose.material3.LinearProgressIndicator
import androidx.compose.material3.MaterialTheme
import androidx.compose.material3.OutlinedTextField
import androidx.compose.material3.PrimaryScrollableTabRow
import androidx.compose.material3.Scaffold
import androidx.compose.material3.SnackbarHost
import androidx.compose.material3.SnackbarHostState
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
import com.aliothmoon.maafw.ui.components.MaaOutlinedButton
import com.aliothmoon.maafw.ui.handbook.HandbookItemIcon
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

    var activeTab by remember { mutableStateOf(RecipeWorkbenchTab.CATALOG) }
    var rawRecipes by remember { mutableStateOf<List<CookingRecipe>>(emptyList()) }
    var detailsCatalog by remember { mutableStateOf(CookingDetailsCatalog.EMPTY) }
    var loading by remember { mutableStateOf(true) }
    var filter by remember { mutableStateOf(RecipeWorkbenchFilter()) }
    var detailStack by remember { mutableStateOf<List<String>>(emptyList()) }
    var showCollectionOverview by remember { mutableStateOf(false) }
    var showLevelDialog by remember { mutableStateOf(false) }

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

    fun toggleRecipeCollected(recipeId: String) {
        uiScope.launch(Dispatchers.IO) {
            effectiveCollectionStore.toggleCollected(recipeId)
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
                        if (!loading) {
                            Surface(
                                shape = RoundedCornerShape(999.dp),
                                color = MaterialTheme.colorScheme.secondaryContainer,
                            ) {
                                Text(
                                    text = stringResource(
                                        R.string.recipe_workbench_count_fmt,
                                        filteredEntries.size,
                                        entries.size,
                                    ),
                                    style = MaterialTheme.typography.labelMedium.copy(
                                        fontWeight = FontWeight.SemiBold,
                                        fontFeatureSettings = "tnum",
                                    ),
                                    color = MaterialTheme.colorScheme.onSecondaryContainer,
                                    modifier = Modifier.padding(horizontal = 10.dp, vertical = 3.dp),
                                )
                            }
                        }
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
                        TextButton(onClick = { filter = RecipeWorkbenchFilter() }) {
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
                // PR #1902：菜谱收集总览进度胶囊 + 烹饪等级设置入口
                if (!loading) {
                    RecipeCollectionProgressBar(
                        collectedCount = collectedCount,
                        totalCount = entries.size,
                        cookingLevel = collectionState.cookingLevel,
                        expanded = showCollectionOverview,
                        onToggleExpand = { showCollectionOverview = !showCollectionOverview },
                        onEditCookingLevel = { showLevelDialog = true },
                        onSelectCollectionFilter = { cf ->
                            filter = filter.copy(collectionFilter = cf)
                        },
                        activeCollectionFilter = filter.collectionFilter,
                        modifier = Modifier
                            .fillMaxWidth()
                            .padding(horizontal = 12.dp, vertical = 4.dp),
                    )
                }

                RecipeSearchAndFilterPanel(
                    filter = filter,
                    hasInventory = usableInventory.isNotEmpty(),
                    onFilterChange = { filter = it },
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
                                MaaOutlinedButton(onClick = { filter = RecipeWorkbenchFilter() }) {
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
    cookingLevel: Int?,
    expanded: Boolean,
    activeCollectionFilter: RecipeCollectionFilter,
    onToggleExpand: () -> Unit,
    onEditCookingLevel: () -> Unit,
    onSelectCollectionFilter: (RecipeCollectionFilter) -> Unit,
    modifier: Modifier = Modifier,
) {
    val scheme = MaterialTheme.colorScheme
    val pct = if (totalCount > 0) ((collectedCount * 100) / totalCount).coerceIn(0, 100) else 0
    val fraction = if (totalCount > 0) (collectedCount.toFloat() / totalCount.toFloat()).coerceIn(0f, 1f) else 0f

    Column(modifier = modifier, verticalArrangement = Arrangement.spacedBy(6.dp)) {
        Row(
            modifier = Modifier.fillMaxWidth(),
            horizontalArrangement = Arrangement.spacedBy(8.dp),
            verticalAlignment = Alignment.CenterVertically,
        ) {
            Surface(
                shape = RoundedCornerShape(999.dp),
                color = if (expanded) scheme.primaryContainer else scheme.secondaryContainer.copy(alpha = 0.72f),
                border = BorderStroke(1.dp, if (expanded) scheme.primary else scheme.outlineVariant),
                modifier = Modifier
                    .clip(RoundedCornerShape(999.dp))
                    .clickable(onClick = onToggleExpand),
            ) {
                Row(
                    modifier = Modifier.padding(horizontal = 12.dp, vertical = 6.dp),
                    verticalAlignment = Alignment.CenterVertically,
                    horizontalArrangement = Arrangement.spacedBy(6.dp),
                ) {
                    Icon(
                        imageVector = Icons.Outlined.Check,
                        contentDescription = null,
                        tint = if (expanded) scheme.onPrimaryContainer else scheme.primary,
                        modifier = Modifier.size(14.dp),
                    )
                    Text(
                        text = stringResource(R.string.recipe_col_pill_fmt, collectedCount, totalCount),
                        style = MaterialTheme.typography.labelMedium.copy(
                            fontWeight = FontWeight.SemiBold,
                            fontFeatureSettings = "tnum",
                        ),
                        color = if (expanded) scheme.onPrimaryContainer else scheme.onSecondaryContainer,
                    )
                }
            }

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

        if (expanded) {
            Surface(
                modifier = Modifier.fillMaxWidth(),
                shape = RoundedCornerShape(12.dp),
                color = scheme.surfaceContainerLow,
                border = BorderStroke(1.dp, scheme.outlineVariant),
            ) {
                Column(
                    modifier = Modifier.fillMaxWidth().padding(12.dp),
                    verticalArrangement = Arrangement.spacedBy(8.dp),
                ) {
                    Row(
                        modifier = Modifier.fillMaxWidth(),
                        horizontalArrangement = Arrangement.SpaceBetween,
                        verticalAlignment = Alignment.CenterVertically,
                    ) {
                        Text(
                            text = stringResource(R.string.recipe_col_progress_title),
                            style = MaterialTheme.typography.labelLarge,
                            fontWeight = FontWeight.SemiBold,
                        )
                        Text(
                            text = stringResource(R.string.recipe_col_progress_detail_fmt, collectedCount, totalCount, pct),
                            style = MaterialTheme.typography.labelMedium.copy(fontFeatureSettings = "tnum"),
                            color = scheme.primary,
                        )
                    }
                    LinearProgressIndicator(
                        progress = { fraction },
                        modifier = Modifier
                            .fillMaxWidth()
                            .height(7.dp)
                            .clip(RoundedCornerShape(4.dp)),
                    )
                    Row(
                        modifier = Modifier.fillMaxWidth().horizontalScroll(rememberScrollState()),
                        horizontalArrangement = Arrangement.spacedBy(6.dp),
                    ) {
                        listOf(
                            RecipeCollectionFilter.ALL to R.string.recipe_col_filter_all,
                            RecipeCollectionFilter.COLLECTED to R.string.recipe_col_filter_collected,
                            RecipeCollectionFilter.UNCOLLECTED to R.string.recipe_col_filter_uncollected,
                        ).forEach { (cf, res) ->
                            FilterChip(
                                selected = activeCollectionFilter == cf,
                                onClick = { onSelectCollectionFilter(cf) },
                                label = { Text(stringResource(res)) },
                            )
                        }
                    }
                }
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

@Composable
private fun RecipeSearchAndFilterPanel(
    filter: RecipeWorkbenchFilter,
    hasInventory: Boolean,
    onFilterChange: (RecipeWorkbenchFilter) -> Unit,
    modifier: Modifier = Modifier,
) {
    val appliances = remember {
        listOf(CookingAppliance.POT, CookingAppliance.OVEN, CookingAppliance.JUICER, CookingAppliance.ANY)
    }
    val categories = remember {
        listOf(
            CookingCategory.SIMPLE,
            CookingCategory.SIGNATURE,
            CookingCategory.BANQUET,
            CookingCategory.SECRET,
            CookingCategory.FREE,
            CookingCategory.MIRACLE,
            CookingCategory.MYSTERIOUS,
        )
    }
    val qualities = remember {
        listOf(CookingQuality.NORMAL, CookingQuality.PURPLE, CookingQuality.GOLD)
    }

    Column(
        modifier = modifier.padding(horizontal = 12.dp, vertical = 6.dp),
        verticalArrangement = Arrangement.spacedBy(4.dp),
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

        FilterChipStrip(label = stringResource(R.string.recipe_workbench_filter_appliance_label)) {
            FilterChip(
                selected = filter.appliance == null,
                onClick = { onFilterChange(filter.copy(appliance = null)) },
                label = { Text(stringResource(R.string.recipe_workbench_filter_all)) },
            )
            appliances.forEach { appliance ->
                FilterChip(
                    selected = filter.appliance == appliance,
                    onClick = { onFilterChange(filter.copy(appliance = if (filter.appliance == appliance) null else appliance)) },
                    label = { Text(stringResource(applianceLabelRes(appliance))) },
                )
            }
        }

        FilterChipStrip(label = stringResource(R.string.recipe_workbench_filter_category_label)) {
            FilterChip(
                selected = filter.category == null,
                onClick = { onFilterChange(filter.copy(category = null)) },
                label = { Text(stringResource(R.string.recipe_workbench_filter_all)) },
            )
            FilterChip(
                selected = filter.stapleOnly,
                onClick = { onFilterChange(filter.copy(stapleOnly = !filter.stapleOnly)) },
                label = { Text(stringResource(R.string.recipe_col_filter_staple)) },
            )
            categories.forEach { category ->
                FilterChip(
                    selected = filter.category == category,
                    onClick = { onFilterChange(filter.copy(category = if (filter.category == category) null else category)) },
                    label = { Text(stringResource(categoryLabelRes(category))) },
                )
            }
        }

        FilterChipStrip(label = stringResource(R.string.recipe_workbench_filter_quality_label)) {
            FilterChip(
                selected = filter.quality == null,
                onClick = { onFilterChange(filter.copy(quality = null)) },
                label = { Text(stringResource(R.string.recipe_workbench_filter_all)) },
            )
            qualities.forEach { quality ->
                val accent = recipeQualityAccentColor(quality)
                FilterChip(
                    selected = filter.quality == quality,
                    onClick = { onFilterChange(filter.copy(quality = if (filter.quality == quality) null else quality)) },
                    leadingIcon = { Box(Modifier.size(8.dp).clip(RoundedCornerShape(999.dp)).background(accent)) },
                    label = { Text(stringResource(qualityLabelRes(quality))) },
                )
            }
            FilterChip(
                selected = filter.zeroRareOnly,
                onClick = { onFilterChange(filter.copy(zeroRareOnly = !filter.zeroRareOnly)) },
                leadingIcon = { Icon(Icons.Outlined.Eco, null, Modifier.size(16.dp)) },
                label = { Text(stringResource(R.string.recipe_workbench_zero_rare_only)) },
            )
            if (hasInventory) {
                FilterChip(
                    selected = filter.craftableOnly,
                    onClick = { onFilterChange(filter.copy(craftableOnly = !filter.craftableOnly)) },
                    label = { Text(stringResource(R.string.recipe_workbench_craftable_only)) },
                )
            }
            listOf(
                RecipeCollectionFilter.COLLECTED to R.string.recipe_col_filter_collected,
                RecipeCollectionFilter.UNCOLLECTED to R.string.recipe_col_filter_uncollected,
            ).forEach { (cf, res) ->
                val active = filter.collectionFilter == cf
                FilterChip(
                    selected = active,
                    onClick = {
                        onFilterChange(
                            filter.copy(collectionFilter = if (active) RecipeCollectionFilter.ALL else cf),
                        )
                    },
                    label = { Text(stringResource(res)) },
                )
            }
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
                    leadingIcon = { Icon(Icons.Outlined.Sort, null, Modifier.size(16.dp)) },
                    label = { Text(stringResource(labelRes)) },
                )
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
