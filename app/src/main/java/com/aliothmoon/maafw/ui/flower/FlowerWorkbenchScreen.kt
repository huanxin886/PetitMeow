package com.aliothmoon.maafw.ui.flower

import android.content.ClipData
import android.content.ClipboardManager
import android.content.Context
import android.widget.Toast
import androidx.annotation.StringRes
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
import androidx.compose.foundation.lazy.LazyColumn
import androidx.compose.foundation.lazy.items
import androidx.compose.foundation.rememberScrollState
import androidx.compose.foundation.shape.CircleShape
import androidx.compose.foundation.shape.RoundedCornerShape
import androidx.compose.material.icons.Icons
import androidx.compose.material.icons.automirrored.filled.ArrowBack
import androidx.compose.material.icons.outlined.ContentCopy
import androidx.compose.material.icons.outlined.Refresh
import androidx.compose.material3.Card
import androidx.compose.material3.CardDefaults
import androidx.compose.material3.CircularProgressIndicator
import androidx.compose.material3.ExperimentalMaterial3Api
import androidx.compose.material3.FilterChip
import androidx.compose.material3.HorizontalDivider
import androidx.compose.material3.Icon
import androidx.compose.material3.IconButton
import androidx.compose.material3.LinearProgressIndicator
import androidx.compose.material3.MaterialTheme
import androidx.compose.material3.PrimaryTabRow
import androidx.compose.material3.Scaffold
import androidx.compose.material3.Switch
import androidx.compose.material3.Tab
import androidx.compose.material3.Text
import androidx.compose.material3.TopAppBar
import com.aliothmoon.maafw.ui.components.MaaButton
import com.aliothmoon.maafw.ui.components.MaaOutlinedButton
import androidx.compose.runtime.Composable
import androidx.compose.runtime.LaunchedEffect
import androidx.compose.runtime.getValue
import androidx.compose.runtime.mutableIntStateOf
import androidx.compose.runtime.mutableStateOf
import androidx.compose.runtime.remember
import androidx.compose.runtime.rememberCoroutineScope
import androidx.compose.runtime.setValue
import androidx.compose.ui.Alignment
import androidx.compose.ui.Modifier
import androidx.compose.ui.draw.clip
import androidx.compose.ui.graphics.Color
import androidx.compose.ui.platform.LocalContext
import androidx.compose.ui.res.stringResource
import androidx.compose.ui.text.font.FontWeight
import androidx.compose.ui.text.style.TextOverflow
import androidx.compose.ui.unit.dp
import androidx.compose.ui.unit.sp
import com.aliothmoon.maafw.R
import com.aliothmoon.maafw.flower.BoundaryMode
import com.aliothmoon.maafw.flower.FlowerBoardAndJournal
import com.aliothmoon.maafw.flower.FlowerCatalog
import com.aliothmoon.maafw.flower.FlowerColorId
import com.aliothmoon.maafw.flower.FlowerDetailEntry
import com.aliothmoon.maafw.flower.FlowerFamilyId
import com.aliothmoon.maafw.flower.FlowerHybrid
import com.aliothmoon.maafw.flower.FlowerRecipe
import com.aliothmoon.maafw.flower.FlowerWorkbenchStore
import com.aliothmoon.maafw.flower.GardenEvaluation
import com.aliothmoon.maafw.flower.GardenEvaluationOptions
import com.aliothmoon.maafw.flower.MAX_FLOWER_STOCK
import com.aliothmoon.maafw.flower.QuantityMode
import com.aliothmoon.maafw.flower.SolveMultiRecipeParams
import com.aliothmoon.maafw.flower.SolveMultiRecipeResult
import com.aliothmoon.maafw.flower.SolveObjective
import com.aliothmoon.maafw.flower.SpaceMode
import com.aliothmoon.maafw.flower.YieldEstimate
import com.aliothmoon.maafw.flower.YieldEstimationMethod
import kotlinx.coroutines.Dispatchers
import kotlinx.coroutines.launch
import kotlinx.coroutines.withContext
import java.util.Locale

private enum class FlowerTab(@param:StringRes val labelRes: Int) {
    PLANNER(R.string.flower_workbench_tab_planner),
    STOCK(R.string.flower_workbench_tab_stock),
    HANDBOOK(R.string.flower_workbench_tab_handbook),
}

private data class SolvedUiBundle(
    val result: SolveMultiRecipeResult,
    val evaluation: GardenEvaluation,
    val yieldEstimate: YieldEstimate,
)

@OptIn(ExperimentalMaterial3Api::class, ExperimentalLayoutApi::class)
@Composable
fun FlowerWorkbenchScreen(
    onBack: () -> Unit,
    modifier: Modifier = Modifier,
) {
    val context = LocalContext.current
    val store = remember(context) { FlowerWorkbenchStore(context.applicationContext) }

    var activeTab by remember { mutableStateOf(FlowerTab.PLANNER) }
    var selectedFamily by remember { mutableStateOf(FlowerFamilyId.DAISY) }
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
    var guestWaterCount by remember { mutableIntStateOf(4) }
    var npcWaterCount by remember { mutableIntStateOf(0) }
    var strictNoByproduct by remember { mutableStateOf(false) }
    var blockedCells by remember { mutableStateOf(emptySet<Pair<Int, Int>>()) }
    var solveTrigger by remember { mutableIntStateOf(0) }

    var solving by remember { mutableStateOf(false) }
    var solvedBundle by remember { mutableStateOf<SolvedUiBundle?>(null) }

    var persistedState by remember { mutableStateOf(FlowerWorkbenchStore.PersistedState()) }
    var persistedVersion by remember { mutableIntStateOf(0) }
    var flowerDetails by remember { mutableStateOf<Map<String, FlowerDetailEntry>>(emptyMap()) }

    LaunchedEffect(Unit) {
        val (loadedState, loadedDetails) = withContext(Dispatchers.IO) {
            store.loadState() to store.loadDetails()
        }
        persistedState = loadedState
        flowerDetails = loadedDetails
    }

    LaunchedEffect(persistedVersion) {
        if (persistedVersion == 0) return@LaunchedEffect
        val snapshot = persistedState
        withContext(Dispatchers.IO) {
            store.saveState(snapshot)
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
        val effectiveRate = FlowerCatalog.computeEffectiveBreedingRate(0.08, guestWaterCount, npcWaterCount)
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
                    effectiveRate = effectiveRate,
                ),
            )
            val evalOpts = GardenEvaluationOptions(
                obstacles = res.obstacles,
                boundaryMode = res.boundaryMode,
                targetFamily = selectedFamily,
                targetColors = selectedRecipes.map { it.result }.distinct(),
            )
            val evaluation = FlowerHybrid.evaluateGarden(res.rows, res.cols, res.cells, evalOpts)
            val yieldEstimate = FlowerHybrid.estimateYieldDistribution(
                rows = res.rows,
                cols = res.cols,
                cells = res.cells,
                options = evalOpts,
                baseRate = 0.08,
                guestWaterCount = guestWaterCount,
                npcWaterCount = npcWaterCount,
            )
            SolvedUiBundle(res, evaluation, yieldEstimate)
        }
        solvedBundle = bundle
        solving = false
    }

    fun updateInventory(family: FlowerFamilyId, color: FlowerColorId, nextValue: Int) {
        val nextInv = FlowerBoardAndJournal.updateFlowerStock(persistedState.inventory, family, color, nextValue)
        if (nextInv === persistedState.inventory) return
        persistedState = persistedState.copy(inventory = nextInv)
        persistedVersion++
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
                            selectedFamily = fam
                            selectedRecipeIds = FlowerCatalog.getFamilyRecipes(fam).firstOrNull()?.let { listOf(it.id) }
                                ?: emptyList()
                            blockedCells = emptySet()
                        }
                    },
                    familyRecipes = familyRecipes,
                    selectedRecipeIds = selectedRecipeIds,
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
                    onCopyPlacementJson = {
                        val bundle = solvedBundle ?: return@PlannerTabContent
                        val cells = FlowerBoardAndJournal.placementCells(bundle.result.cells, bundle.result.obstacles)
                        val payload = FlowerBoardAndJournal.buildPlacementActionJson(
                            action = "place",
                            rows = bundle.result.rows,
                            cols = bundle.result.cols,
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
                    onSelectFamily = { selectedFamily = it },
                    inventory = persistedState.inventory,
                    onUpdateInventory = ::updateInventory,
                    onOpenRecipeInPlanner = { recipe ->
                        selectedFamily = recipe.family
                        selectedRecipeIds = listOf(recipe.id)
                        activeTab = FlowerTab.PLANNER
                    },
                )

                FlowerTab.HANDBOOK -> HandbookTabContent(
                    selectedFamily = selectedFamily,
                    onSelectFamily = { selectedFamily = it },
                    inventory = persistedState.inventory,
                    details = flowerDetails,
                )
            }
        }
    }
}

@OptIn(ExperimentalLayoutApi::class)
@Composable
private fun PlannerTabContent(
    selectedFamily: FlowerFamilyId,
    onSelectFamily: (FlowerFamilyId) -> Unit,
    familyRecipes: List<FlowerRecipe>,
    selectedRecipeIds: List<String>,
    onToggleRecipe: (FlowerRecipe) -> Unit,
    rows: Int,
    cols: Int,
    onRowsChange: (Int) -> Unit,
    onColsChange: (Int) -> Unit,
    spaceMode: SpaceMode,
    onSpaceModeChange: (SpaceMode) -> Unit,
    boundaryMode: BoundaryMode,
    onBoundaryModeChange: (BoundaryMode) -> Unit,
    objective: SolveObjective,
    onObjectiveChange: (SolveObjective) -> Unit,
    guestWaterCount: Int,
    onGuestWaterChange: (Int) -> Unit,
    npcWaterCount: Int,
    onNpcWaterChange: (Int) -> Unit,
    strictNoByproduct: Boolean,
    onStrictNoByproductChange: (Boolean) -> Unit,
    blockedCells: Set<Pair<Int, Int>>,
    onToggleBlockedCell: (Int, Int) -> Unit,
    solving: Boolean,
    solvedBundle: SolvedUiBundle?,
    onCopyPlacementJson: () -> Unit,
) {
    LazyColumn(
        modifier = Modifier.fillMaxSize(),
        contentPadding = PaddingValues(16.dp),
        verticalArrangement = Arrangement.spacedBy(12.dp),
    ) {
        item {
            SectionCard(title = stringResource(R.string.flower_workbench_step_family)) {
                FlowRow(
                    horizontalArrangement = Arrangement.spacedBy(8.dp),
                    verticalArrangement = Arrangement.spacedBy(4.dp),
                ) {
                    FlowerCatalog.FAMILIES.forEach { family ->
                        FilterChip(
                            selected = family == selectedFamily,
                            onClick = { onSelectFamily(family) },
                            label = { Text(family.zhName) },
                        )
                    }
                }
            }
        }

        item {
            SectionCard(title = stringResource(R.string.flower_workbench_step_recipe)) {
                FlowRow(
                    horizontalArrangement = Arrangement.spacedBy(8.dp),
                    verticalArrangement = Arrangement.spacedBy(4.dp),
                ) {
                    familyRecipes.forEach { recipe ->
                        val selected = recipe.id in selectedRecipeIds
                        val swatch = FlowerCatalog.getSwatch(recipe.result)
                        val targetName = FlowerCatalog.getFlowerZhColorName(recipe.family, recipe.result)
                        val p1 = FlowerCatalog.getFlowerZhColorName(recipe.family, recipe.parentA)
                        val p2 = FlowerCatalog.getFlowerZhColorName(recipe.family, recipe.parentB)
                        FilterChip(
                            selected = selected,
                            onClick = { onToggleRecipe(recipe) },
                            leadingIcon = { ColorDot(bgHex = swatch.bgHex, sizeDp = 12) },
                            label = { Text("$targetName ($p1+$p2)") },
                        )
                    }
                }
            }
        }

        item {
            SectionCard(title = stringResource(R.string.flower_workbench_step_params)) {
                Row(
                    modifier = Modifier.fillMaxWidth(),
                    horizontalArrangement = Arrangement.SpaceBetween,
                    verticalAlignment = Alignment.CenterVertically,
                ) {
                    StepperControl(stringResource(R.string.flower_workbench_rows), rows, 3, 9, onRowsChange)
                    StepperControl(stringResource(R.string.flower_workbench_cols), cols, 3, 9, onColsChange)
                }
                Spacer(Modifier.height(8.dp))
                Row(
                    modifier = Modifier.fillMaxWidth(),
                    horizontalArrangement = Arrangement.SpaceBetween,
                    verticalAlignment = Alignment.CenterVertically,
                ) {
                    StepperControl(stringResource(R.string.flower_workbench_guest_water), guestWaterCount, 0, 4, onGuestWaterChange)
                    StepperControl(stringResource(R.string.flower_workbench_npc_water), npcWaterCount, 0, 4, onNpcWaterChange)
                }
                Spacer(Modifier.height(8.dp))
                FlowRow(horizontalArrangement = Arrangement.spacedBy(8.dp)) {
                    FilterChip(
                        selected = spaceMode == SpaceMode.CUSTOM,
                        onClick = { onSpaceModeChange(SpaceMode.CUSTOM) },
                        label = { Text(stringResource(R.string.flower_workbench_space_custom)) },
                    )
                    FilterChip(
                        selected = spaceMode == SpaceMode.UNBOUNDED,
                        onClick = { onSpaceModeChange(SpaceMode.UNBOUNDED) },
                        label = { Text(stringResource(R.string.flower_workbench_space_unbounded)) },
                    )
                    FilterChip(
                        selected = boundaryMode == BoundaryMode.OPEN_GRASS,
                        onClick = { onBoundaryModeChange(BoundaryMode.OPEN_GRASS) },
                        label = { Text(stringResource(R.string.flower_workbench_boundary_open_grass)) },
                    )
                    FilterChip(
                        selected = boundaryMode == BoundaryMode.WALLED,
                        onClick = { onBoundaryModeChange(BoundaryMode.WALLED) },
                        label = { Text(stringResource(R.string.flower_workbench_boundary_walled)) },
                    )
                    FilterChip(
                        selected = objective == SolveObjective.MAX_EXPECTED,
                        onClick = { onObjectiveChange(SolveObjective.MAX_EXPECTED) },
                        label = { Text(stringResource(R.string.flower_workbench_obj_max_expected)) },
                    )
                    FilterChip(
                        selected = objective == SolveObjective.MAX_JUDGMENTS,
                        onClick = { onObjectiveChange(SolveObjective.MAX_JUDGMENTS) },
                        label = { Text(stringResource(R.string.flower_workbench_obj_max_judgments)) },
                    )
                }
                Spacer(Modifier.height(4.dp))
                Row(
                    modifier = Modifier.fillMaxWidth(),
                    horizontalArrangement = Arrangement.SpaceBetween,
                    verticalAlignment = Alignment.CenterVertically,
                ) {
                    Text(stringResource(R.string.flower_workbench_strict_no_byproduct), style = MaterialTheme.typography.bodyMedium)
                    Switch(
                        checked = strictNoByproduct,
                        onCheckedChange = onStrictNoByproductChange,
                    )
                }
            }
        }

        item {
            SectionCard(title = stringResource(R.string.flower_workbench_step_result)) {
                if (solving) {
                    Row(
                        modifier = Modifier
                            .fillMaxWidth()
                            .padding(vertical = 24.dp),
                        horizontalArrangement = Arrangement.Center,
                        verticalAlignment = Alignment.CenterVertically,
                    ) {
                        CircularProgressIndicator(modifier = Modifier.size(24.dp), strokeWidth = 2.dp)
                        Spacer(Modifier.width(12.dp))
                        Text(stringResource(R.string.flower_workbench_solving))
                    }
                } else if (solvedBundle == null) {
                    Text(
                        stringResource(R.string.flower_workbench_select_recipe_hint),
                        style = MaterialTheme.typography.bodyMedium,
                        color = MaterialTheme.colorScheme.onSurfaceVariant,
                    )
                } else {
                    val res = solvedBundle.result
                    val eval = solvedBundle.evaluation
                    val y = solvedBundle.yieldEstimate
                    val methodTag = when (y.estimationMethod) {
                        YieldEstimationMethod.EXACT -> stringResource(R.string.flower_workbench_method_exact_dp)
                        YieldEstimationMethod.MONTE_CARLO -> stringResource(R.string.flower_workbench_method_deterministic_mc)
                    }
                    val atLeastTwo = y.pmf.drop(2).sum().coerceIn(0.0, 1.0)
                    val atLeastThree = y.pmf.drop(3).sum().coerceIn(0.0, 1.0)

                    Text(
                        text = stringResource(
                            R.string.flower_workbench_yield_summary_fmt,
                            y.expectedTargetYield,
                            eval.plantedCount,
                            eval.activeSpawnSlots,
                            methodTag,
                        ),
                        style = MaterialTheme.typography.titleSmall,
                        fontWeight = FontWeight.SemiBold,
                    )
                    Spacer(Modifier.height(4.dp))
                    Text(
                        text = stringResource(
                            R.string.flower_workbench_yield_prob_fmt,
                            y.atLeastOneProb * 100.0,
                            atLeastTwo * 100.0,
                            atLeastThree * 100.0,
                        ),
                        style = MaterialTheme.typography.bodySmall,
                        color = MaterialTheme.colorScheme.onSurfaceVariant,
                    )
                    if (eval.byproductJudgments > 0) {
                        Spacer(Modifier.height(4.dp))
                        Text(
                            text = stringResource(R.string.flower_workbench_byproduct_warning_fmt, eval.byproductJudgments),
                            style = MaterialTheme.typography.bodySmall,
                            color = MaterialTheme.colorScheme.error,
                        )
                    }
                    Spacer(Modifier.height(10.dp))

                    // Garden Grid
                    Column(
                        modifier = Modifier
                            .fillMaxWidth()
                            .horizontalScroll(rememberScrollState()),
                        verticalArrangement = Arrangement.spacedBy(4.dp),
                    ) {
                        for (r in 0 until res.rows) {
                            Row(horizontalArrangement = Arrangement.spacedBy(4.dp)) {
                                for (c in 0 until res.cols) {
                                    val idx = r * res.cols + c
                                    val isBlocked = res.obstacles.getOrElse(idx) { false }
                                    val cell = res.cells.getOrNull(idx)
                                    val comp = eval.spawnCompetition.getOrElse(idx) { 0 }
                                    val isSpawn = cell == null && !isBlocked && comp > 0
                                    val swatch = cell?.let { FlowerCatalog.getSwatch(it.color) }
                                    val bg = when {
                                        isBlocked -> MaterialTheme.colorScheme.surfaceVariant
                                        swatch != null -> Color(swatch.bgHex)
                                        isSpawn -> MaterialTheme.colorScheme.primaryContainer.copy(alpha = 0.45f)
                                        else -> MaterialTheme.colorScheme.surface
                                    }
                                    val fg = when {
                                        swatch != null -> Color(swatch.fgHex)
                                        else -> MaterialTheme.colorScheme.onSurface
                                    }
                                    val borderColor = when {
                                        isBlocked -> MaterialTheme.colorScheme.outline
                                        swatch != null -> MaterialTheme.colorScheme.outline.copy(alpha = 0.7f)
                                        isSpawn -> MaterialTheme.colorScheme.primary
                                        else -> MaterialTheme.colorScheme.outlineVariant
                                    }
                                    Box(
                                        modifier = Modifier
                                            .size(40.dp)
                                            .clip(RoundedCornerShape(6.dp))
                                            .background(bg)
                                            .border(1.dp, borderColor, RoundedCornerShape(6.dp))
                                            .clickable { onToggleBlockedCell(r, c) },
                                        contentAlignment = Alignment.Center,
                                    ) {
                                        val label = when {
                                            isBlocked -> "×"
                                            cell != null -> FlowerCatalog.getFlowerZhColorName(cell.family, cell.color).take(2)
                                            isSpawn -> "·"
                                            else -> ""
                                        }
                                        Text(
                                            text = label,
                                            fontSize = 11.sp,
                                            fontWeight = if (cell != null) FontWeight.Bold else FontWeight.Normal,
                                            color = fg,
                                            maxLines = 1,
                                            overflow = TextOverflow.Clip,
                                        )
                                    }
                                }
                            }
                        }
                    }

                    // PMF bars
                    if (y.pmf.size > 1) {
                        Spacer(Modifier.height(12.dp))
                        Text(stringResource(R.string.flower_workbench_pmf_title), style = MaterialTheme.typography.labelMedium)
                        Spacer(Modifier.height(4.dp))
                        val maxK = minOf(y.pmf.size - 1, 6)
                        for (k in 0..maxK) {
                            val p = y.pmf[k].coerceIn(0.0, 1.0)
                            Row(
                                modifier = Modifier.fillMaxWidth(),
                                verticalAlignment = Alignment.CenterVertically,
                                horizontalArrangement = Arrangement.spacedBy(8.dp),
                            ) {
                                Text(
                                    text = stringResource(R.string.flower_workbench_pmf_count_fmt, k),
                                    modifier = Modifier.width(34.dp),
                                    style = MaterialTheme.typography.bodySmall,
                                )
                                LinearProgressIndicator(
                                    progress = { p.toFloat() },
                                    modifier = Modifier
                                        .weight(1f)
                                        .height(8.dp)
                                        .clip(RoundedCornerShape(4.dp)),
                                )
                                Text(
                                    text = String.format(Locale.US, "%4.1f%%", p * 100.0),
                                    modifier = Modifier.width(46.dp),
                                    style = MaterialTheme.typography.bodySmall,
                                )
                            }
                        }
                    }

                    Spacer(Modifier.height(12.dp))
                    MaaButton(
                        onClick = onCopyPlacementJson,
                        modifier = Modifier.fillMaxWidth(),
                    ) {
                        Icon(Icons.Outlined.ContentCopy, contentDescription = null, modifier = Modifier.size(18.dp))
                        Spacer(Modifier.width(8.dp))
                        Text(stringResource(R.string.flower_workbench_copy_placement_json))
                    }
                }
            }
        }
    }
}

@OptIn(ExperimentalLayoutApi::class)
@Composable
private fun StockTabContent(
    selectedFamily: FlowerFamilyId,
    onSelectFamily: (FlowerFamilyId) -> Unit,
    inventory: Map<String, Int>,
    onUpdateInventory: (FlowerFamilyId, FlowerColorId, Int) -> Unit,
    onOpenRecipeInPlanner: (FlowerRecipe) -> Unit,
) {
    val recommendations = remember(inventory) {
        FlowerBoardAndJournal.buildBreedRecommendations(inventory).take(8)
    }
    val groupedTiers = remember(selectedFamily) {
        FlowerCatalog.getFamilyColorTiers(selectedFamily)
            .groupBy { it.second }
            .toSortedMap()
    }

    LazyColumn(
        modifier = Modifier.fillMaxSize(),
        contentPadding = PaddingValues(16.dp),
        verticalArrangement = Arrangement.spacedBy(12.dp),
    ) {
        item {
            SectionCard(title = stringResource(R.string.flower_workbench_recommend_title)) {
                if (recommendations.isEmpty()) {
                    Text(
                        stringResource(R.string.flower_workbench_recommend_empty),
                        style = MaterialTheme.typography.bodySmall,
                        color = MaterialTheme.colorScheme.onSurfaceVariant,
                    )
                } else {
                    recommendations.forEachIndexed { idx, rec ->
                        if (idx > 0) HorizontalDivider(modifier = Modifier.padding(vertical = 6.dp))
                        val famName = rec.family.zhName
                        val targetName = FlowerCatalog.getFlowerZhColorName(rec.family, rec.result)
                        val p1 = FlowerCatalog.getFlowerZhColorName(rec.family, rec.parentA)
                        val p2 = FlowerCatalog.getFlowerZhColorName(rec.family, rec.parentB)
                        val selfCrossSuffix = if (rec.selfCross) {
                            stringResource(R.string.flower_workbench_self_cross_suffix)
                        } else {
                            ""
                        }
                        Row(
                            modifier = Modifier.fillMaxWidth(),
                            horizontalArrangement = Arrangement.SpaceBetween,
                            verticalAlignment = Alignment.CenterVertically,
                        ) {
                            Column(modifier = Modifier.weight(1f)) {
                                Text(
                                    "$famName · $targetName",
                                    style = MaterialTheme.typography.titleSmall,
                                    fontWeight = FontWeight.Medium,
                                )
                                Text(
                                    stringResource(R.string.flower_workbench_recipe_fmt, p1, p2) + selfCrossSuffix,
                                    style = MaterialTheme.typography.bodySmall,
                                    color = MaterialTheme.colorScheme.onSurfaceVariant,
                                )
                            }
                            MaaOutlinedButton(onClick = { onOpenRecipeInPlanner(rec.recipe) }) {
                                Text(stringResource(R.string.flower_workbench_go_solve))
                            }
                        }
                    }
                }
            }
        }

        item {
            SectionCard(title = stringResource(R.string.flower_workbench_stock_input_title)) {
                FlowRow(
                    horizontalArrangement = Arrangement.spacedBy(8.dp),
                    verticalArrangement = Arrangement.spacedBy(4.dp),
                ) {
                    FlowerCatalog.FAMILIES.forEach { family ->
                        FilterChip(
                            selected = family == selectedFamily,
                            onClick = { onSelectFamily(family) },
                            label = { Text(family.zhName) },
                        )
                    }
                }
                Spacer(Modifier.height(8.dp))
                groupedTiers.forEach { (gen, pairs) ->
                    Text(
                        text = if (gen == 0) {
                            stringResource(R.string.flower_workbench_base_colors)
                        } else {
                            stringResource(R.string.flower_workbench_gen_colors_fmt, gen)
                        },
                        style = MaterialTheme.typography.labelMedium,
                        color = MaterialTheme.colorScheme.primary,
                        modifier = Modifier.padding(top = 6.dp, bottom = 4.dp),
                    )
                    pairs.forEach { (colorId, _) ->
                        val key = FlowerCatalog.flowerKey(selectedFamily, colorId)
                        val qty = inventory[key] ?: 0
                        val swatch = FlowerCatalog.getSwatch(colorId)
                        Row(
                            modifier = Modifier
                                .fillMaxWidth()
                                .padding(vertical = 4.dp),
                            horizontalArrangement = Arrangement.SpaceBetween,
                            verticalAlignment = Alignment.CenterVertically,
                        ) {
                            Row(
                                verticalAlignment = Alignment.CenterVertically,
                                horizontalArrangement = Arrangement.spacedBy(8.dp),
                            ) {
                                ColorDot(bgHex = swatch.bgHex, sizeDp = 14)
                                Text(
                                    FlowerCatalog.getFlowerZhColorName(selectedFamily, colorId),
                                    style = MaterialTheme.typography.bodyMedium,
                                )
                            }
                            StepperControl(
                                label = "",
                                value = qty,
                                min = 0,
                                max = MAX_FLOWER_STOCK,
                                onChange = { next -> onUpdateInventory(selectedFamily, colorId, next) },
                            )
                        }
                    }
                }
            }
        }
    }
}

@OptIn(ExperimentalLayoutApi::class)
@Composable
private fun HandbookTabContent(
    selectedFamily: FlowerFamilyId,
    onSelectFamily: (FlowerFamilyId) -> Unit,
    inventory: Map<String, Int>,
    details: Map<String, FlowerDetailEntry>,
) {
    val groupedTiers = remember(selectedFamily) {
        FlowerCatalog.getFamilyColorTiers(selectedFamily)
            .groupBy { it.second }
            .toSortedMap()
    }
    val stages = remember(selectedFamily, inventory) {
        FlowerBoardAndJournal.unlockStages(FlowerCatalog.getFamilyRecipes(selectedFamily), inventory)
    }

    LazyColumn(
        modifier = Modifier.fillMaxSize(),
        contentPadding = PaddingValues(16.dp),
        verticalArrangement = Arrangement.spacedBy(12.dp),
    ) {
        item {
            SectionCard(title = stringResource(R.string.flower_workbench_select_family)) {
                FlowRow(
                    horizontalArrangement = Arrangement.spacedBy(8.dp),
                    verticalArrangement = Arrangement.spacedBy(4.dp),
                ) {
                    FlowerCatalog.FAMILIES.forEach { family ->
                        FilterChip(
                            selected = family == selectedFamily,
                            onClick = { onSelectFamily(family) },
                            label = { Text(family.zhName) },
                        )
                    }
                }
            }
        }

        if (stages.isNotEmpty()) {
            item {
                val listSep = stringResource(R.string.flower_workbench_list_sep)
                SectionCard(title = stringResource(R.string.flower_workbench_unlock_path_title_fmt, stages.size)) {
                    stages.forEachIndexed { idx, stageRecipes ->
                        val targetNames = stageRecipes.map { r ->
                            FlowerCatalog.getFlowerZhColorName(r.family, r.result)
                        }.distinct()
                        Text(
                            text = stringResource(
                                R.string.flower_workbench_unlock_stage_fmt,
                                idx + 1,
                                targetNames.joinToString(listSep),
                            ),
                            style = MaterialTheme.typography.bodySmall,
                        )
                    }
                }
            }
        }

        items(groupedTiers.entries.toList()) { (gen, pairs) ->
            SectionCard(
                title = if (gen == 0) {
                    stringResource(R.string.flower_workbench_base_handbook)
                } else {
                    stringResource(R.string.flower_workbench_gen_handbook_fmt, gen)
                },
            ) {
                pairs.forEachIndexed { idx, (colorId, _) ->
                    if (idx > 0) HorizontalDivider(modifier = Modifier.padding(vertical = 6.dp))
                    val swatch = FlowerCatalog.getSwatch(colorId)
                    val detail = FlowerCatalog.lookupDetail(details, selectedFamily, colorId)
                    Row(
                        modifier = Modifier.fillMaxWidth(),
                        verticalAlignment = Alignment.CenterVertically,
                        horizontalArrangement = Arrangement.spacedBy(10.dp),
                    ) {
                        ColorDot(bgHex = swatch.bgHex, sizeDp = 16)
                        Column(modifier = Modifier.weight(1f)) {
                            Text(
                                text = detail?.name ?: FlowerCatalog.getFlowerIconName(selectedFamily, colorId),
                                style = MaterialTheme.typography.titleSmall,
                                fontWeight = FontWeight.Medium,
                            )
                            if (detail != null) {
                                val qualityText = stringResource(R.string.flower_workbench_quality_fmt, detail.quality)
                                val priceSuffix = if (detail.price > 0) {
                                    stringResource(R.string.flower_workbench_price_suffix_fmt, detail.price)
                                } else {
                                    ""
                                }
                                Text(
                                    text = buildString {
                                        append(qualityText)
                                        append(priceSuffix)
                                        if (detail.description.isNotBlank()) {
                                            append(" · ")
                                            append(detail.description.take(36))
                                        }
                                    },
                                    style = MaterialTheme.typography.bodySmall,
                                    color = MaterialTheme.colorScheme.onSurfaceVariant,
                                    maxLines = 2,
                                    overflow = TextOverflow.Ellipsis,
                                )
                            }
                        }
                    }
                }
            }
        }
    }
}

@Composable
private fun SectionCard(
    title: String,
    content: @Composable () -> Unit,
) {
    Card(
        modifier = Modifier.fillMaxWidth(),
        colors = CardDefaults.cardColors(containerColor = MaterialTheme.colorScheme.surfaceContainerLow),
        border = BorderStroke(1.dp, MaterialTheme.colorScheme.outlineVariant),
    ) {
        Column(modifier = Modifier.padding(14.dp)) {
            Text(
                text = title,
                style = MaterialTheme.typography.titleSmall,
                fontWeight = FontWeight.SemiBold,
            )
            Spacer(Modifier.height(8.dp))
            content()
        }
    }
}

@Composable
private fun StepperControl(
    label: String,
    value: Int,
    min: Int,
    max: Int,
    onChange: (Int) -> Unit,
) {
    Row(
        verticalAlignment = Alignment.CenterVertically,
        horizontalArrangement = Arrangement.spacedBy(6.dp),
    ) {
        if (label.isNotEmpty()) {
            Text(label, style = MaterialTheme.typography.bodyMedium)
        }
        MaaOutlinedButton(
            onClick = { if (value > min) onChange(value - 1) },
            contentPadding = PaddingValues(horizontal = 10.dp, vertical = 2.dp),
            modifier = Modifier.height(32.dp),
        ) {
            Text("-")
        }
        Text(
            text = value.toString(),
            style = MaterialTheme.typography.bodyMedium,
            fontWeight = FontWeight.Medium,
            modifier = Modifier.width(28.dp),
        )
        MaaOutlinedButton(
            onClick = { if (value < max) onChange(value + 1) },
            contentPadding = PaddingValues(horizontal = 10.dp, vertical = 2.dp),
            modifier = Modifier.height(32.dp),
        ) {
            Text("+")
        }
    }
}

@Composable
private fun ColorDot(bgHex: Long, sizeDp: Int) {
    Box(
        modifier = Modifier
            .size(sizeDp.dp)
            .clip(CircleShape)
            .background(Color(bgHex))
            .border(0.5.dp, MaterialTheme.colorScheme.outline, CircleShape),
    )
}
