package com.aliothmoon.maafw.ui.flower

import com.aliothmoon.maafw.ui.components.PetitHelpButton
import android.content.ClipData
import android.content.ClipboardManager
import android.content.Context
import android.widget.Toast
import androidx.annotation.StringRes
import androidx.compose.foundation.layout.Arrangement
import androidx.compose.foundation.layout.Column
import androidx.compose.foundation.layout.Row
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
import androidx.compose.ui.Alignment
import androidx.compose.ui.Modifier
import androidx.compose.ui.platform.LocalContext
import androidx.compose.ui.res.stringResource
import androidx.compose.ui.text.style.TextOverflow
import androidx.compose.ui.unit.dp
import androidx.lifecycle.compose.collectAsStateWithLifecycle
import com.aliothmoon.maafw.R
import com.aliothmoon.maafw.flower.BoundaryMode
import com.aliothmoon.maafw.flower.FlowerBoardAndJournal
import com.aliothmoon.maafw.flower.FlowerCatalog
import com.aliothmoon.maafw.flower.FlowerColorId
import com.aliothmoon.maafw.flower.FlowerDetailEntry
import com.aliothmoon.maafw.flower.FlowerFamilyId
import com.aliothmoon.maafw.flower.FlowerHybrid
import com.aliothmoon.maafw.flower.FlowerPlantCell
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
import com.aliothmoon.maafw.stats.AccountScopedStatsBus
import com.aliothmoon.maafw.ui.handbook.HandbookProgressGroup
import com.aliothmoon.maafw.ui.handbook.HandbookProgressPill
import com.aliothmoon.maafw.ui.handbook.HandbookProgressSection
import com.aliothmoon.maafw.ui.handbook.HandbookProgressSheet
import com.aliothmoon.maafw.ui.handbook.HandbookProgressUndoState
import com.aliothmoon.maafw.ui.handbook.ProgressBatchAction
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
    DYE(R.string.flower_dye_tab_title),
}

internal enum class GardenBrushMode {
    OBSTACLE,
    PLANT,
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
    onLaunchFlowerPlacement: ((payloadJson: String) -> Unit)? = null,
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
    var brushMode by remember { mutableStateOf(GardenBrushMode.OBSTACLE) }
    var brushColor by remember {
        mutableStateOf<FlowerColorId?>(FlowerCatalog.getFamilyColorTiers(FlowerFamilyId.DAISY).firstOrNull()?.first)
    }
    var manualCells by remember { mutableStateOf<List<FlowerPlantCell?>?>(null) }
    var solveTrigger by remember { mutableIntStateOf(0) }
    var dyeLookupSourceId by remember { mutableStateOf<String?>(null) }
    var dyeLookupRevision by remember { mutableIntStateOf(0) }

    var solving by remember { mutableStateOf(false) }
    var solvedBundle by remember { mutableStateOf<SolvedUiBundle?>(null) }

    var persistedState by remember { mutableStateOf(FlowerWorkbenchStore.PersistedState()) }
    var stateLoaded by remember { mutableStateOf(false) }
    var hasLocalEdits by remember { mutableStateOf(false) }
    var flowerDetails by remember { mutableStateOf<Map<String, FlowerDetailEntry>>(emptyMap()) }
    var progressSheetOpen by remember { mutableStateOf(false) }
    val registryState by AccountScopedStatsBus.registryState.collectAsStateWithLifecycle()
    val activeAccountKey = registryState.activeAccountKey.ifBlank { "default" }
    var progressUndoByAccount by remember {
        mutableStateOf<Map<String, HandbookProgressUndoState>>(emptyMap())
    }
    val currentUndoState = progressUndoByAccount[activeAccountKey] ?: HandbookProgressUndoState.EMPTY
    val allFlowerKeys = remember {
        FlowerFamilyId.entries.flatMap { fam ->
            FlowerCatalog.getFamilyColorTiers(fam).map { (color, _) -> FlowerCatalog.flowerKey(fam, color) }
        }
    }
    val totalCollectedFlowers = remember(persistedState.collected, allFlowerKeys) {
        allFlowerKeys.count { it in persistedState.collected }
    }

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
        manualCells,
        solveTrigger,
    ) {
        if (selectedRecipes.isEmpty() && manualCells == null) {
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
        val activeManual = manualCells?.takeIf { spaceMode == SpaceMode.CUSTOM && it.size == rows * cols }
        val bundle = withContext(Dispatchers.Default) {
            val res = if (activeManual != null) {
                val sanitized = activeManual.mapIndexed { idx, cell ->
                    if (obstacleArray[idx]) null else cell
                }
                val usedCounts = LinkedHashMap<FlowerColorId, Int>()
                for (c in sanitized) {
                    if (c != null) usedCounts[c.color] = (usedCounts[c.color] ?: 0) + 1
                }
                SolveMultiRecipeResult(
                    rows = rows,
                    cols = cols,
                    cells = sanitized,
                    obstacles = obstacleArray,
                    boundaryMode = boundaryMode,
                    parentColors = selectedRecipes.flatMap { listOf(it.parentA, it.parentB) }.distinct(),
                    usedByColor = usedCounts,
                    unusedByColor = emptyMap(),
                    totalUsed = sanitized.count { it != null },
                    totalUnused = 0,
                )
            } else {
                FlowerHybrid.solveMultiRecipeFlowerLayout(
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
            }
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
        val toggledKey = FlowerCatalog.flowerKey(family, color)
        persistedState = nextState
        hasLocalEdits = true
        progressUndoByAccount = progressUndoByAccount + (
            activeAccountKey to currentUndoState.invalidateForExternalChange(setOf(toggledKey))
        )
        FlowerWorkbenchPersistExecutor.enqueue(store, nextState)
    }

    fun applyProgressBatch(targetKey: String, itemIds: List<String>, action: ProgressBatchAction) {
        if (!stateLoaded || store.isPersistBlocked) return
        val validIds = itemIds.filter { it in FlowerCatalog.KNOWN_FLOWER_KEYS }
        val (nextUndo, nextCollected) = currentUndoState.recordOperation(
            targetKey = targetKey,
            itemIds = validIds,
            currentCollectedIds = persistedState.collected,
            action = action,
        )
        if (nextCollected == persistedState.collected) return
        val nextState = persistedState.copy(collected = nextCollected)
        persistedState = nextState
        hasLocalEdits = true
        progressUndoByAccount = progressUndoByAccount + (activeAccountKey to nextUndo)
        FlowerWorkbenchPersistExecutor.enqueue(store, nextState)
    }

    fun undoProgressBatch(targetKey: String) {
        if (!stateLoaded || store.isPersistBlocked) return
        val outcome = currentUndoState.undoOperation(targetKey, persistedState.collected) ?: return
        val (nextUndo, restoredCollected) = outcome
        val nextState = persistedState.copy(collected = restoredCollected)
        persistedState = nextState
        hasLocalEdits = true
        progressUndoByAccount = progressUndoByAccount + (activeAccountKey to nextUndo)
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
                title = {
                    Row(
                        verticalAlignment = Alignment.CenterVertically,
                        horizontalArrangement = Arrangement.spacedBy(8.dp),
                    ) {
                        Text(
                            text = stringResource(R.string.flower_workbench_title),
                            maxLines = 1,
                            overflow = TextOverflow.Ellipsis,
                        )
                        HandbookProgressPill(
                            label = stringResource(R.string.hb_exp_progress_pill_collected),
                            collected = if (stateLoaded) totalCollectedFlowers else null,
                            total = allFlowerKeys.size,
                            onClick = { progressSheetOpen = true },
                        )
                    }
                },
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
                        IconButton(
                            onClick = {
                                manualCells = null
                                solveTrigger++
                            },
                        ) {
                            Icon(
                                Icons.Outlined.Refresh,
                                contentDescription = stringResource(R.string.flower_workbench_re_solve),
                            )
                        }
                    }
                    PetitHelpButton(workbenchId = "flower_dye")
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
                        text = {
                            Text(
                                text = stringResource(tab.labelRes),
                                maxLines = 1,
                                overflow = androidx.compose.ui.text.style.TextOverflow.Ellipsis,
                            )
                        },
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
                            manualCells = null
                            brushColor = FlowerCatalog.getFamilyColorTiers(fam).firstOrNull()?.first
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
                        manualCells = null
                    },
                    onColsChange = { newC ->
                        cols = newC.coerceIn(3, 9)
                        blockedCells = blockedCells.filter { (r, c) -> r < rows && c < cols }.toSet()
                        manualCells = null
                    },
                    spaceMode = spaceMode,
                    onSpaceModeChange = { nextMode ->
                        spaceMode = nextMode
                        if (nextMode != SpaceMode.CUSTOM) manualCells = null
                    },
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
                    brushMode = brushMode,
                    onBrushModeChange = { brushMode = it },
                    brushColor = brushColor,
                    onBrushColorChange = { nextColor ->
                        brushColor = nextColor
                        brushMode = GardenBrushMode.PLANT
                    },
                    isManualMode = manualCells != null,
                    onClearGarden = {
                        if (spaceMode == SpaceMode.CUSTOM) {
                            manualCells = List(rows * cols) { null }
                        }
                    },
                    onClearObstacles = {
                        blockedCells = emptySet()
                    },
                    onRestoreAutoLayout = {
                        manualCells = null
                        solveTrigger++
                    },
                    onCellTap = { r, c ->
                        if (spaceMode != SpaceMode.CUSTOM || r !in 0 until rows || c !in 0 until cols) return@PlannerTabContent
                        val idx = r * cols + c
                        val key = r to c
                        when (brushMode) {
                            GardenBrushMode.OBSTACLE -> {
                                val addingObstacle = key !in blockedCells
                                blockedCells = if (addingObstacle) blockedCells + key else blockedCells - key
                                val curManual = manualCells
                                if (addingObstacle && curManual != null && idx < curManual.size) {
                                    manualCells = curManual.toMutableList().also { it[idx] = null }
                                }
                            }
                            GardenBrushMode.PLANT -> {
                                val base = manualCells?.takeIf { it.size == rows * cols }
                                    ?: solvedBundle?.placementLayout?.cells?.takeIf { it.size == rows * cols }
                                    ?: List(rows * cols) { null }
                                val nextList = base.toMutableList()
                                val targetColor = brushColor
                                if (targetColor == null) {
                                    nextList[idx] = null
                                } else {
                                    if (key in blockedCells) blockedCells = blockedCells - key
                                    nextList[idx] = FlowerPlantCell(selectedFamily, targetColor)
                                }
                                manualCells = nextList
                            }
                        }
                    },
                    solving = solving,
                    solvedBundle = solvedBundle,
                    details = flowerDetails,
                    canLaunchPlacement = onLaunchFlowerPlacement != null,
                    onLaunchPlacement = {
                        val bundle = solvedBundle ?: return@PlannerTabContent
                        val placement = bundle.placementLayout
                        val cells = FlowerBoardAndJournal.placementCells(placement.cells, placement.obstacles)
                        val payload = FlowerBoardAndJournal.buildPlacementActionJson(
                            action = "place",
                            rows = placement.rows,
                            cols = placement.cols,
                            cells = cells,
                        )
                        onLaunchFlowerPlacement?.invoke(payload)
                    },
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
                        manualCells = null
                        activeTab = FlowerTab.PLANNER
                    },
                    onOpenDyeLookup = { sourceId ->
                        dyeLookupSourceId = sourceId
                        dyeLookupRevision++
                        activeTab = FlowerTab.DYE
                    },
                )

                FlowerTab.DYE -> FlowerDyeTabContent(
                    details = flowerDetails,
                    initialFlowerSourceId = dyeLookupSourceId,
                    lookupRevision = dyeLookupRevision,
                    onJumpToFlowerHandbook = { fam, _ ->
                        filterState = filterState.resetForInventoryJump(fam)
                        activeTab = FlowerTab.HANDBOOK
                    },
                )
            }
        }
    }

    // 页头进度明细弹窗 (#1903)：按花系与按杂交代数双视角全选/清空与原位撤销
    if (progressSheetOpen && stateLoaded) {
        val familyGroups = remember {
            FlowerFamilyId.entries.map { fam ->
                HandbookProgressGroup(
                    id = fam.id,
                    sectionKey = "family",
                    title = fam.zhName,
                    itemIds = FlowerCatalog.getFamilyColorTiers(fam).map { (color, _) ->
                        FlowerCatalog.flowerKey(fam, color)
                    },
                )
            }
        }
        val tierMap = remember {
            val grouped = sortedMapOf<Int, MutableList<String>>()
            for (fam in FlowerFamilyId.entries) {
                for ((color, gen) in FlowerCatalog.getFamilyColorTiers(fam)) {
                    grouped.getOrPut(gen) { ArrayList() }.add(FlowerCatalog.flowerKey(fam, color))
                }
            }
            grouped
        }
        val tierGroups = tierMap.entries.map { (gen, ids) ->
            HandbookProgressGroup(
                id = "gen_$gen",
                sectionKey = "tier",
                title = if (gen == 0) {
                    stringResource(R.string.hb_exp_progress_group_flower_base)
                } else {
                    stringResource(R.string.hb_exp_progress_group_flower_gen_fmt, gen)
                },
                itemIds = ids,
            )
        }
        val sections = listOf(
            HandbookProgressSection("family", stringResource(R.string.hb_exp_progress_sec_by_family), familyGroups),
            HandbookProgressSection("tier", stringResource(R.string.hb_exp_progress_sec_by_flower_tier), tierGroups),
        )
        HandbookProgressSheet(
            title = stringResource(R.string.hb_exp_progress_sheet_flower),
            allItemIds = allFlowerKeys,
            collectedIds = persistedState.collected,
            sections = sections,
            undoState = currentUndoState,
            onApplyBatch = ::applyProgressBatch,
            onUndoBatch = ::undoProgressBatch,
            onDismiss = { progressSheetOpen = false },
        )
    }
}
