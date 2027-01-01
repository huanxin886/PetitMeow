package com.aliothmoon.maafw.ui.flower

import android.content.ClipData
import android.content.ClipboardManager
import android.content.Context
import android.widget.Toast
import androidx.annotation.StringRes
import androidx.compose.foundation.layout.Column
import androidx.compose.foundation.layout.fillMaxSize
import androidx.compose.foundation.layout.padding
import androidx.compose.material.icons.Icons
import androidx.compose.material.icons.automirrored.filled.ArrowBack
import androidx.compose.material.icons.outlined.Refresh
import androidx.compose.material3.ExperimentalMaterial3Api
import androidx.compose.material3.Icon
import androidx.compose.material3.IconButton
import androidx.compose.material3.PrimaryTabRow
import androidx.compose.material3.Scaffold
import androidx.compose.material3.Tab
import androidx.compose.material3.Text
import androidx.compose.material3.TopAppBar
import androidx.compose.runtime.Composable
import androidx.compose.runtime.DisposableEffect
import androidx.compose.runtime.LaunchedEffect
import androidx.compose.runtime.getValue
import androidx.compose.runtime.mutableIntStateOf
import androidx.compose.runtime.mutableStateOf
import androidx.compose.runtime.remember
import androidx.compose.runtime.rememberUpdatedState
import androidx.compose.runtime.setValue
import androidx.compose.ui.Modifier
import androidx.compose.ui.platform.LocalContext
import androidx.compose.ui.res.stringResource
import com.aliothmoon.maafw.R
import com.aliothmoon.maafw.flower.BoundaryMode
import com.aliothmoon.maafw.flower.FlowerBoardAndJournal
import com.aliothmoon.maafw.flower.FlowerCatalog
import com.aliothmoon.maafw.flower.FlowerColorId
import com.aliothmoon.maafw.flower.FlowerDetailEntry
import com.aliothmoon.maafw.flower.FlowerFamilyId
import com.aliothmoon.maafw.flower.FlowerHybrid
import com.aliothmoon.maafw.flower.FlowerPlacementLayout
import com.aliothmoon.maafw.flower.FlowerScanSyncCoordinator
import com.aliothmoon.maafw.flower.FlowerWorkbenchStore
import com.aliothmoon.maafw.flower.FlowerYield
import com.aliothmoon.maafw.flower.GardenEvaluation
import com.aliothmoon.maafw.flower.GardenEvaluationOptions
import com.aliothmoon.maafw.flower.QuantityMode
import com.aliothmoon.maafw.flower.SolveMultiRecipeParams
import com.aliothmoon.maafw.flower.SolveMultiRecipeResult
import com.aliothmoon.maafw.flower.SolveObjective
import com.aliothmoon.maafw.flower.SpaceMode
import com.aliothmoon.maafw.flower.YieldEstimate
import kotlinx.coroutines.CoroutineScope
import kotlinx.coroutines.Dispatchers
import kotlinx.coroutines.SupervisorJob
import kotlinx.coroutines.launch
import kotlinx.coroutines.sync.Mutex
import kotlinx.coroutines.sync.withLock
import kotlinx.coroutines.withContext

/**
 * 模块级有序异步落盘协调器：独立于 Compose 生命周期运行，
 * 串行合并最新快照写盘，杜绝快速编辑后立刻退出导致最后一次库存/收集变更丢失。
 */
private object FlowerWorkbenchPersistExecutor {
    private val scope = CoroutineScope(SupervisorJob() + Dispatchers.IO)
    private val stateLock = Any()
    private val ioMutex = Mutex()
    private var pendingStore: FlowerWorkbenchStore? = null
    private var pendingState: FlowerWorkbenchStore.PersistedState? = null
    private var lastWrittenState: FlowerWorkbenchStore.PersistedState? = null
    private var pendingGeneration: Long = 0L
    private var flushedGeneration: Long = 0L
    private var drainActive: Boolean = false

    fun enqueue(store: FlowerWorkbenchStore, state: FlowerWorkbenchStore.PersistedState) {
        val shouldStartDrain = synchronized(stateLock) {
            if (pendingGeneration > flushedGeneration && pendingState == state && pendingStore === store) {
                return
            }
            if (pendingGeneration == flushedGeneration && lastWrittenState == state) {
                return
            }
            pendingStore = store
            pendingState = state
            pendingGeneration++
            if (!drainActive) {
                drainActive = true
                true
            } else {
                false
            }
        }
        if (shouldStartDrain) {
            scope.launch { drainLoop() }
        }
    }

    suspend fun loadLatest(store: FlowerWorkbenchStore): FlowerWorkbenchStore.PersistedState =
        withContext(Dispatchers.IO) {
            ioMutex.withLock {
                drainPendingLocked()
                val loaded = store.loadState()
                synchronized(stateLock) {
                    if (pendingGeneration == flushedGeneration) {
                        lastWrittenState = loaded
                    }
                }
                loaded
            }
        }

    private suspend fun drainLoop() {
        withContext(Dispatchers.IO) {
            ioMutex.withLock {
                drainPendingLocked()
            }
        }
    }

    private fun drainPendingLocked() {
        while (true) {
            val task = synchronized(stateLock) {
                val targetStore = pendingStore
                val targetState = pendingState
                if (targetStore == null || targetState == null || pendingGeneration <= flushedGeneration) {
                    drainActive = false
                    return
                }
                Triple(targetStore, targetState, pendingGeneration)
            }
            val (targetStore, targetState, gen) = task
            val savedOk = runCatching { targetStore.saveState(targetState).isSuccess }.getOrDefault(false)
            synchronized(stateLock) {
                if (gen > flushedGeneration) {
                    flushedGeneration = gen
                }
                if (savedOk) {
                    lastWrittenState = targetState
                }
            }
        }
    }
}

private enum class FlowerTab(@param:StringRes val labelRes: Int) {
    PLANNER(R.string.flower_workbench_tab_planner),
    STOCK(R.string.flower_workbench_tab_stock),
    HANDBOOK(R.string.flower_workbench_tab_handbook),
}

internal data class SolvedUiBundle(
    val result: SolveMultiRecipeResult,
    val placementLayout: FlowerPlacementLayout,
    val evaluation: GardenEvaluation,
    val yieldEstimate: YieldEstimate,
)

@OptIn(ExperimentalMaterial3Api::class)
@Composable
fun FlowerWorkbenchScreen(
    onBack: () -> Unit,
    modifier: Modifier = Modifier,
    scanSyncCoordinator: FlowerScanSyncCoordinator? = null,
) {
    val context = LocalContext.current
    val store = remember(context) { FlowerWorkbenchStore(context.applicationContext) }
    val effectiveScanCoordinator = remember(scanSyncCoordinator) {
        scanSyncCoordinator ?: FlowerScanSyncCoordinator()
    }

    var activeTab by remember { mutableStateOf(FlowerTab.PLANNER) }
    var filterState by remember { mutableStateOf(FlowerWorkbenchFilterState()) }
    val selectedFamily = filterState.selectedFamily
    val familyRecipes = remember(selectedFamily) {
        FlowerCatalog.getFamilyRecipes(selectedFamily)
    }
    var selectedRecipeIds by remember {
        mutableStateOf(
            FlowerCatalog.getFamilyRecipes(FlowerFamilyId.DAISY).firstOrNull()?.let { listOf(it.id) } ?: emptyList(),
        )
    }

    var rows by remember { mutableIntStateOf(5) }
    var cols by remember { mutableIntStateOf(5) }
    var spaceMode by remember { mutableStateOf(SpaceMode.CUSTOM) }
    var boundaryMode by remember { mutableStateOf(BoundaryMode.OPEN_GRASS) }
    var objective by remember { mutableStateOf(SolveObjective.MAX_EXPECTED) }
    var breedingModel by remember { mutableStateOf(FlowerYield.DEFAULT_BREEDING_MODEL) }
    var baseRatePct by remember {
        mutableStateOf(FlowerYield.MODEL_DEFAULT_BASE_RATE_PCT[FlowerYield.DEFAULT_BREEDING_MODEL] ?: 28.0)
    }
    var guestWaterCount by remember { mutableIntStateOf(4) }
    var npcWaterCount by remember { mutableIntStateOf(0) }
    var strictNoByproduct by remember { mutableStateOf(false) }
    var blockedCells by remember { mutableStateOf(emptySet<Pair<Int, Int>>()) }
    var solveTrigger by remember { mutableIntStateOf(0) }

    var solving by remember { mutableStateOf(false) }
    var solvedBundle by remember { mutableStateOf<SolvedUiBundle?>(null) }

    var persistedState by remember { mutableStateOf(FlowerWorkbenchStore.PersistedState()) }
    var stateLoaded by remember { mutableStateOf(false) }
    var hasLocalEdits by remember { mutableStateOf(false) }
    var flowerDetails by remember { mutableStateOf<Map<String, FlowerDetailEntry>>(emptyMap()) }

    LaunchedEffect(store, effectiveScanCoordinator) {
        effectiveScanCoordinator.onWorkbenchOpened()
        val (loadedState, loadedDetails) = withContext(Dispatchers.IO) {
            FlowerWorkbenchPersistExecutor.loadLatest(store) to store.loadDetails()
        }
        flowerDetails = loadedDetails
        // PR #1639：严格在最新持久化库存载入完成后再消费待合并扫描，防止旧内存覆盖最新库存。
        effectiveScanCoordinator.onLatestStateLoaded()
        val pendingMerge = effectiveScanCoordinator.consumeIfReady(loadedState)
        if (pendingMerge != null) {
            val (mergedState, mergeReport) = pendingMerge
            persistedState = mergedState
            if (mergeReport.seen.isNotEmpty() && !store.isPersistBlocked) {
                hasLocalEdits = true
                FlowerWorkbenchPersistExecutor.enqueue(store, mergedState)
                Toast.makeText(
                    context,
                    context.getString(R.string.flower_workbench_scan_synced_fmt, mergeReport.seen.size),
                    Toast.LENGTH_SHORT,
                ).show()
            }
        } else {
            persistedState = loadedState
        }
        stateLoaded = true
    }

    val latestPersistedState by rememberUpdatedState(persistedState)
    val latestStateLoaded by rememberUpdatedState(stateLoaded)
    val latestHasLocalEdits by rememberUpdatedState(hasLocalEdits)

    DisposableEffect(store, effectiveScanCoordinator) {
        onDispose {
            effectiveScanCoordinator.onWorkbenchClosed()
            if (latestStateLoaded && latestHasLocalEdits && !store.isPersistBlocked) {
                FlowerWorkbenchPersistExecutor.enqueue(store, latestPersistedState)
            }
        }
    }

    val selectedRecipes = remember(familyRecipes, selectedRecipeIds) {
        familyRecipes.filter { it.id in selectedRecipeIds }
    }

    LaunchedEffect(
        selectedFamily,
        selectedRecipeIds,
        rows,
        cols,
        spaceMode,
        boundaryMode,
        objective,
        breedingModel,
        baseRatePct,
        guestWaterCount,
        npcWaterCount,
        strictNoByproduct,
        blockedCells,
        solveTrigger,
    ) {
        if (selectedRecipes.isEmpty()) {
            solvedBundle = null
            solving = false
            return@LaunchedEffect
        }
        solving = true
        val baseRate = (baseRatePct / 100.0).coerceIn(0.005, 0.95)
        val effectiveRate = FlowerCatalog.computeEffectiveBreedingRate(baseRate, guestWaterCount, npcWaterCount)
        val obstacleArray = BooleanArray(rows * cols) { idx ->
            val r = idx / cols
            val c = idx % cols
            (r to c) in blockedCells
        }
        val bundle = withContext(Dispatchers.Default) {
            val res = FlowerHybrid.solveMultiRecipeFlowerLayout(
                SolveMultiRecipeParams(
                    family = selectedFamily,
                    recipes = selectedRecipes,
                    spaceMode = spaceMode,
                    rows = rows,
                    cols = cols,
                    obstacles = if (spaceMode == SpaceMode.CUSTOM) obstacleArray else null,
                    boundaryMode = boundaryMode,
                    quantityMode = QuantityMode.UNLIMITED,
                    strictNoByproduct = strictNoByproduct,
                    objective = objective,
                    breedingModel = breedingModel,
                    effectiveRate = effectiveRate,
                ),
            )
            // PR #1638：不限空间无障碍开放草地阵型裁剪外围空行列后再做展示与自动摆放尺寸校验。
            val placementLayout = FlowerBoardAndJournal.flowerPlacementLayout(spaceMode, res)
            val evalOpts = GardenEvaluationOptions(
                obstacles = placementLayout.obstacles,
                boundaryMode = placementLayout.boundaryMode,
                targetFamily = selectedFamily,
                targetColors = selectedRecipes.map { it.result }.distinct(),
                breedingModel = breedingModel,
            )
            val evaluation = FlowerHybrid.evaluateGarden(
                placementLayout.rows,
                placementLayout.cols,
                placementLayout.cells,
                evalOpts,
            )
            val yieldEstimate = FlowerHybrid.estimateYieldDistribution(
                rows = placementLayout.rows,
                cols = placementLayout.cols,
                cells = placementLayout.cells,
                options = evalOpts,
                baseRate = baseRate,
                guestWaterCount = guestWaterCount,
                npcWaterCount = npcWaterCount,
            )
            SolvedUiBundle(res, placementLayout, evaluation, yieldEstimate)
        }
        solvedBundle = bundle
        solving = false
    }

    fun updateInventory(family: FlowerFamilyId, color: FlowerColorId, nextValue: Int) {
        if (!stateLoaded || store.isPersistBlocked) return
        val nextState = FlowerWorkbenchStore.updateStock(
            state = persistedState,
            family = family,
            color = color,
            qty = nextValue,
        )
        if (nextState == persistedState) return
        persistedState = nextState
        hasLocalEdits = true
        FlowerWorkbenchPersistExecutor.enqueue(store, nextState)
    }

    fun toggleCollected(family: FlowerFamilyId, color: FlowerColorId) {
        if (!stateLoaded || store.isPersistBlocked) return
        val nextState = FlowerWorkbenchStore.toggleCollected(
            state = persistedState,
            family = family,
            color = color,
        )
        if (nextState == persistedState) return
        persistedState = nextState
        hasLocalEdits = true
        FlowerWorkbenchPersistExecutor.enqueue(store, nextState)
    }

    fun importScanJson(rawJson: String) {
        if (!stateLoaded || store.isPersistBlocked) return
        val counts = FlowerBoardAndJournal.parseFlowerScanPayload(rawJson)
        val (nextState, merged) = FlowerWorkbenchStore.applyFlowerScanResult(persistedState, counts)
        if (merged.seen.isEmpty()) {
            Toast.makeText(
                context,
                context.getString(R.string.flower_workbench_scan_no_match),
                Toast.LENGTH_SHORT,
            ).show()
            return
        }
        persistedState = nextState
        hasLocalEdits = true
        FlowerWorkbenchPersistExecutor.enqueue(store, nextState)
        Toast.makeText(
            context,
            context.getString(R.string.flower_workbench_scan_synced_fmt, merged.seen.size),
            Toast.LENGTH_SHORT,
        ).show()
    }

    Scaffold(
        modifier = modifier.fillMaxSize(),
        topBar = {
            TopAppBar(
                title = { Text(stringResource(R.string.flower_workbench_title)) },
                navigationIcon = {
                    IconButton(onClick = onBack) {
                        Icon(
                            Icons.AutoMirrored.Filled.ArrowBack,
                            contentDescription = stringResource(R.string.flower_workbench_back),
                        )
                    }
                },
                actions = {
                    if (activeTab == FlowerTab.PLANNER) {
                        IconButton(onClick = { solveTrigger++ }) {
                            Icon(
                                Icons.Outlined.Refresh,
                                contentDescription = stringResource(R.string.flower_workbench_re_solve),
                            )
                        }
                    }
                },
            )
        },
    ) { innerPadding ->
        Column(
            modifier = Modifier
                .fillMaxSize()
                .padding(innerPadding),
        ) {
            PrimaryTabRow(selectedTabIndex = activeTab.ordinal) {
                FlowerTab.entries.forEach { tab ->
                    Tab(
                        selected = activeTab == tab,
                        onClick = { activeTab = tab },
                        text = { Text(stringResource(tab.labelRes)) },
                    )
                }
            }

            when (activeTab) {
                FlowerTab.PLANNER -> PlannerTabContent(
                    selectedFamily = selectedFamily,
                    onSelectFamily = { fam ->
                        if (fam != selectedFamily) {
                            filterState = filterState.selectFamily(fam)
                            selectedRecipeIds = FlowerCatalog.getFamilyRecipes(fam).firstOrNull()?.let { listOf(it.id) }
                                ?: emptyList()
                            blockedCells = emptySet()
                        }
                    },
                    familyRecipes = familyRecipes,
                    selectedRecipeIds = selectedRecipeIds,
                    recipeFilter = filterState.recipeFilter,
                    onRecipeFilterChange = { next -> filterState = filterState.copy(recipeFilter = next) },
                    inventory = persistedState.inventory,
                    collected = persistedState.collected,
                    onToggleRecipe = { recipe ->
                        val next = if (recipe.id in selectedRecipeIds) {
                            selectedRecipeIds.filterNot { it == recipe.id }
                        } else if (FlowerHybrid.canToggleMultiRecipe(selectedRecipes, recipe)) {
                            selectedRecipeIds + recipe.id
                        } else {
                            listOf(recipe.id)
                        }
                        selectedRecipeIds = next
                    },
                    onJumpToFillStock = {
                        // PR #1640：从排阵跳转填写库存时清除图鉴三类筛选，避免看不到目标亲本花色。
                        filterState = filterState.resetForInventoryJump(selectedFamily)
                        activeTab = FlowerTab.STOCK
                    },
                    rows = rows,
                    cols = cols,
                    onRowsChange = { newR ->
                        rows = newR.coerceIn(3, 9)
                        blockedCells = blockedCells.filter { (r, c) -> r < rows && c < cols }.toSet()
                    },
                    onColsChange = { newC ->
                        cols = newC.coerceIn(3, 9)
                        blockedCells = blockedCells.filter { (r, c) -> r < rows && c < cols }.toSet()
                    },
                    spaceMode = spaceMode,
                    onSpaceModeChange = { spaceMode = it },
                    boundaryMode = boundaryMode,
                    onBoundaryModeChange = { boundaryMode = it },
                    objective = objective,
                    onObjectiveChange = { objective = it },
                    breedingModel = breedingModel,
                    onBreedingModelChange = { nextModel ->
                        baseRatePct = FlowerYield.switchBreedingModel(breedingModel, nextModel, baseRatePct)
                        breedingModel = nextModel
                    },
                    baseRatePct = baseRatePct,
                    onBaseRatePctChange = { baseRatePct = it.coerceIn(5.0, 65.0) },
                    guestWaterCount = guestWaterCount,
                    onGuestWaterChange = { guestWaterCount = it.coerceIn(0, 4) },
                    npcWaterCount = npcWaterCount,
                    onNpcWaterChange = { npcWaterCount = it.coerceIn(0, 4) },
                    strictNoByproduct = strictNoByproduct,
                    onStrictNoByproductChange = { strictNoByproduct = it },
                    blockedCells = blockedCells,
                    onToggleBlockedCell = { r, c ->
                        if (spaceMode == SpaceMode.CUSTOM) {
                            val key = r to c
                            blockedCells = if (key in blockedCells) blockedCells - key else blockedCells + key
                        }
                    },
                    solving = solving,
                    solvedBundle = solvedBundle,
                    details = flowerDetails,
                    onCopyPlacementJson = {
                        val bundle = solvedBundle ?: return@PlannerTabContent
                        val placement = bundle.placementLayout
                        val cells = FlowerBoardAndJournal.placementCells(placement.cells, placement.obstacles)
                        val payload = FlowerBoardAndJournal.buildPlacementActionJson(
                            action = "place",
                            rows = placement.rows,
                            cols = placement.cols,
                            cells = cells,
                        )
                        val cm = context.getSystemService(Context.CLIPBOARD_SERVICE) as? ClipboardManager
                        cm?.setPrimaryClip(ClipData.newPlainText("flower_placement", payload))
                        Toast.makeText(
                            context,
                            context.getString(R.string.flower_workbench_copied_placement_json),
                            Toast.LENGTH_SHORT,
                        ).show()
                    },
                )

                FlowerTab.STOCK -> StockTabContent(
                    selectedFamily = selectedFamily,
                    onSelectFamily = { fam -> filterState = filterState.selectFamily(fam) },
                    inventory = persistedState.inventory,
                    details = flowerDetails,
                    onUpdateInventory = ::updateInventory,
                    onImportScanJson = ::importScanJson,
                    onOpenRecipeInPlanner = { recipe ->
                        filterState = filterState.selectFamily(recipe.family)
                        selectedRecipeIds = listOf(recipe.id)
                        activeTab = FlowerTab.PLANNER
                    },
                )

                FlowerTab.HANDBOOK -> HandbookTabContent(
                    selectedFamily = selectedFamily,
                    onSelectFamily = { fam -> filterState = filterState.selectFamily(fam) },
                    roadmapTargetColor = filterState.roadmapTargetColor,
                    onSelectRoadmapTarget = { color ->
                        filterState = filterState.copy(roadmapTargetColor = color)
                    },
                    handbookFilter = filterState.handbookFilter,
                    onHandbookFilterChange = { next ->
                        filterState = filterState.copy(handbookFilter = next)
                    },
                    inventory = persistedState.inventory,
                    collected = persistedState.collected,
                    details = flowerDetails,
                    onToggleCollected = ::toggleCollected,
                    onImportScanJson = ::importScanJson,
                    onOpenRecipeInPlanner = { recipe ->
                        filterState = filterState.copy(
                            selectedFamily = recipe.family,
                            recipeFilter = filterState.recipeFilter.copy(highlightColor = recipe.result),
                        )
                        selectedRecipeIds = listOf(recipe.id)
                        activeTab = FlowerTab.PLANNER
                    },
                )
            }
        }
    }
}
