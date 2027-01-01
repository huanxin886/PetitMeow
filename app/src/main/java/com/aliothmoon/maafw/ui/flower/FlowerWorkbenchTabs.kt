package com.aliothmoon.maafw.ui.flower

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
import androidx.compose.foundation.layout.requiredSize
import androidx.compose.foundation.layout.size
import androidx.compose.foundation.layout.width
import androidx.compose.foundation.lazy.LazyColumn
import androidx.compose.foundation.rememberScrollState
import androidx.compose.foundation.shape.RoundedCornerShape
import androidx.compose.material.icons.Icons
import androidx.compose.material.icons.outlined.Block
import androidx.compose.material.icons.outlined.ContentCopy
import androidx.compose.material.icons.outlined.DeleteOutline
import androidx.compose.material.icons.outlined.LocalFlorist
import androidx.compose.material.icons.outlined.PlayArrow
import androidx.compose.material3.AlertDialog
import androidx.compose.material3.Card
import androidx.compose.material3.CardDefaults
import androidx.compose.material3.CircularProgressIndicator
import androidx.compose.material3.FilterChip
import androidx.compose.material3.HorizontalDivider
import androidx.compose.material3.Icon
import androidx.compose.material3.LinearProgressIndicator
import androidx.compose.material3.MaterialTheme
import androidx.compose.material3.OutlinedTextField
import androidx.compose.material3.Slider
import androidx.compose.material3.Surface
import androidx.compose.material3.Switch
import androidx.compose.material3.Text
import androidx.compose.material3.TextButton
import androidx.compose.runtime.Composable
import androidx.compose.runtime.getValue
import androidx.compose.runtime.mutableStateOf
import androidx.compose.runtime.remember
import androidx.compose.runtime.setValue
import androidx.compose.ui.Alignment
import androidx.compose.ui.Modifier
import androidx.compose.ui.draw.clip
import androidx.compose.ui.graphics.Color
import androidx.compose.ui.graphics.SolidColor
import androidx.compose.ui.graphics.luminance
import androidx.compose.ui.res.stringResource
import androidx.compose.ui.text.font.FontWeight
import androidx.compose.ui.text.style.TextOverflow
import androidx.compose.ui.unit.dp
import androidx.compose.ui.unit.sp
import com.aliothmoon.maafw.R
import com.aliothmoon.maafw.flower.BoundaryMode
import com.aliothmoon.maafw.flower.BreedingModel
import com.aliothmoon.maafw.flower.FlowerBoardAndJournal
import com.aliothmoon.maafw.flower.FlowerCatalog
import com.aliothmoon.maafw.flower.FlowerColorId
import com.aliothmoon.maafw.flower.FlowerColorSwatch
import com.aliothmoon.maafw.flower.FlowerDetailEntry
import com.aliothmoon.maafw.flower.FlowerFamilyId
import com.aliothmoon.maafw.flower.FlowerPlantCell
import com.aliothmoon.maafw.flower.FlowerRecipe
import com.aliothmoon.maafw.flower.FlowerYield
import com.aliothmoon.maafw.flower.MAX_FLOWER_STOCK
import com.aliothmoon.maafw.flower.SolveObjective
import com.aliothmoon.maafw.flower.SpaceMode
import com.aliothmoon.maafw.flower.YieldEstimationMethod
import com.aliothmoon.maafw.ui.components.MaaButton
import com.aliothmoon.maafw.ui.components.MaaOutlinedButton
import com.aliothmoon.maafw.ui.handbook.HandbookFlowerIcon
import java.util.Locale

/** 游戏内单区块承载负载参考常量（对齐上游 `flowerGarden.ts`：总负载 10,000 / 单株 75 = 133 株）。 */
internal const val CHUNK_LOAD_LIMIT: Int = 10_000
internal const val FLOWER_LOAD: Int = 75
internal const val CHUNK_FLOWER_CAP: Int = CHUNK_LOAD_LIMIT / FLOWER_LOAD

@OptIn(ExperimentalLayoutApi::class)
@Composable
internal fun PlannerTabContent(
    selectedFamily: FlowerFamilyId,
    onSelectFamily: (FlowerFamilyId) -> Unit,
    familyRecipes: List<FlowerRecipe>,
    selectedRecipeIds: List<String>,
    recipeFilter: FlowerRecipeFilter,
    onRecipeFilterChange: (FlowerRecipeFilter) -> Unit,
    inventory: Map<String, Int>,
    collected: Set<String>,
    onToggleRecipe: (FlowerRecipe) -> Unit,
    onJumpToFillStock: () -> Unit,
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
    breedingModel: BreedingModel,
    onBreedingModelChange: (BreedingModel) -> Unit,
    baseRatePct: Double,
    onBaseRatePctChange: (Double) -> Unit,
    guestWaterCount: Int,
    onGuestWaterChange: (Int) -> Unit,
    npcWaterCount: Int,
    onNpcWaterChange: (Int) -> Unit,
    strictNoByproduct: Boolean,
    onStrictNoByproductChange: (Boolean) -> Unit,
    blockedCells: Set<Pair<Int, Int>>,
    brushMode: GardenBrushMode,
    onBrushModeChange: (GardenBrushMode) -> Unit,
    brushColor: FlowerColorId?,
    onBrushColorChange: (FlowerColorId?) -> Unit,
    isManualMode: Boolean,
    onClearGarden: () -> Unit,
    onClearObstacles: () -> Unit,
    onRestoreAutoLayout: () -> Unit,
    onCellTap: (Int, Int) -> Unit,
    solving: Boolean,
    solvedBundle: SolvedUiBundle?,
    details: Map<String, FlowerDetailEntry>,
    canLaunchPlacement: Boolean,
    onLaunchPlacement: () -> Unit,
    onCopyPlacementJson: () -> Unit,
) {
    val representativeColor = remember(selectedFamily) {
        resolveFamilyRepresentativeColor(selectedFamily)
    }
    val primaryTargetColor = remember(familyRecipes, selectedRecipeIds, representativeColor) {
        familyRecipes.firstOrNull { it.id in selectedRecipeIds }?.result ?: representativeColor
    }
    val shopKeys = remember(details) { FlowerCatalog.shopFlowerKeys(details) }
    val effectiveFilter = remember(recipeFilter, primaryTargetColor) {
        if (recipeFilter.highlightColor == null) {
            recipeFilter.copy(highlightColor = primaryTargetColor)
        } else {
            recipeFilter
        }
    }
    val filteredRecipes = remember(selectedFamily, familyRecipes, inventory, collected, shopKeys, effectiveFilter) {
        filterAndHighlightRecipes(
            family = selectedFamily,
            recipes = familyRecipes,
            inventory = inventory,
            collected = collected,
            shopFlowerKeys = shopKeys,
            filter = effectiveFilter,
        )
    }
    val availableGenerations = remember(selectedFamily, familyRecipes) {
        val tiers = FlowerCatalog.getFamilyColorTiers(selectedFamily).toMap()
        familyRecipes.mapNotNull { tiers[it.result] }.distinct().sorted()
    }

    LazyColumn(
        modifier = Modifier.fillMaxSize(),
        contentPadding = PaddingValues(16.dp),
        verticalArrangement = Arrangement.spacedBy(12.dp),
    ) {
        item {
            SectionCard(
                title = stringResource(R.string.flower_workbench_step_family),
                leading = {
                    FlowerVariantBadgeIcon(
                        familyId = selectedFamily,
                        colorId = representativeColor,
                        size = 24.dp,
                        details = details,
                    )
                },
            ) {
                FlowerFamilySelectorChips(
                    selectedFamily = selectedFamily,
                    onSelectFamily = onSelectFamily,
                    details = details,
                )
            }
        }

        item {
            SectionCard(
                title = stringResource(R.string.flower_workbench_step_recipe),
                leading = {
                    FlowerVariantBadgeIcon(
                        familyId = selectedFamily,
                        colorId = primaryTargetColor,
                        size = 24.dp,
                        details = details,
                    )
                },
            ) {
                // Wave 4C：配方多维筛选（可配对 / 未收集 / 代数）与路线图高亮提示
                FlowRow(
                    horizontalArrangement = Arrangement.spacedBy(6.dp),
                    verticalArrangement = Arrangement.spacedBy(4.dp),
                ) {
                    FilterChip(
                        selected = !recipeFilter.craftableOnly && !recipeFilter.uncollectedTargetOnly && recipeFilter.generation == null,
                        onClick = { onRecipeFilterChange(FlowerRecipeFilter()) },
                        label = { Text(stringResource(R.string.flower_workbench_recipe_filter_all)) },
                    )
                    FilterChip(
                        selected = recipeFilter.craftableOnly,
                        onClick = { onRecipeFilterChange(recipeFilter.copy(craftableOnly = !recipeFilter.craftableOnly)) },
                        label = { Text(stringResource(R.string.flower_workbench_recipe_filter_craftable)) },
                    )
                    FilterChip(
                        selected = recipeFilter.uncollectedTargetOnly,
                        onClick = {
                            onRecipeFilterChange(
                                recipeFilter.copy(uncollectedTargetOnly = !recipeFilter.uncollectedTargetOnly),
                            )
                        },
                        label = { Text(stringResource(R.string.flower_workbench_recipe_filter_uncollected)) },
                    )
                    availableGenerations.forEach { gen ->
                        FilterChip(
                            selected = recipeFilter.generation == gen,
                            onClick = {
                                onRecipeFilterChange(
                                    recipeFilter.copy(generation = if (recipeFilter.generation == gen) null else gen),
                                )
                            },
                            label = { Text(stringResource(R.string.flower_workbench_recipe_gen_fmt, gen)) },
                        )
                    }
                }
                Spacer(Modifier.height(6.dp))
                if (filteredRecipes.isEmpty()) {
                    Text(
                        text = stringResource(R.string.flower_workbench_recipe_filter_empty),
                        style = MaterialTheme.typography.bodySmall,
                        color = MaterialTheme.colorScheme.onSurfaceVariant,
                    )
                } else {
                    FlowRow(
                        horizontalArrangement = Arrangement.spacedBy(8.dp),
                        verticalArrangement = Arrangement.spacedBy(8.dp),
                    ) {
                        filteredRecipes.forEach { item ->
                            FlowerRecipeFormulaChip(
                                recipe = item.recipe,
                                selected = item.recipe.id in selectedRecipeIds,
                                details = details,
                                highlightKind = item.highlightKind,
                                onClick = { onToggleRecipe(item.recipe) },
                            )
                        }
                    }
                }
                Spacer(Modifier.height(8.dp))
                Row(
                    modifier = Modifier.fillMaxWidth(),
                    horizontalArrangement = Arrangement.SpaceBetween,
                    verticalAlignment = Alignment.CenterVertically,
                ) {
                    Text(
                        text = stringResource(
                            R.string.flower_workbench_recipe_highlight_fmt,
                            FlowerCatalog.getFlowerZhColorName(selectedFamily, primaryTargetColor),
                        ),
                        style = MaterialTheme.typography.labelSmall,
                        color = MaterialTheme.colorScheme.onSurfaceVariant,
                    )
                    TextButton(onClick = onJumpToFillStock) {
                        Text(stringResource(R.string.flower_workbench_jump_fill_stock))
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
                Spacer(Modifier.height(8.dp))
                Text(
                    text = stringResource(R.string.flower_workbench_breeding_model_label),
                    style = MaterialTheme.typography.labelMedium,
                    fontWeight = FontWeight.SemiBold,
                )
                FlowRow(horizontalArrangement = Arrangement.spacedBy(8.dp)) {
                    FilterChip(
                        selected = breedingModel == BreedingModel.M3,
                        onClick = { onBreedingModelChange(BreedingModel.M3) },
                        label = { Text(stringResource(R.string.flower_workbench_model_m3)) },
                    )
                    FilterChip(
                        selected = breedingModel == BreedingModel.M1,
                        onClick = { onBreedingModelChange(BreedingModel.M1) },
                        label = { Text(stringResource(R.string.flower_workbench_model_m1)) },
                    )
                }
                Text(
                    text = stringResource(R.string.flower_workbench_model_hint),
                    style = MaterialTheme.typography.bodySmall,
                    color = MaterialTheme.colorScheme.onSurfaceVariant,
                )
                Spacer(Modifier.height(6.dp))
                val effectivePct = FlowerCatalog.computeEffectiveBreedingRate(
                    baseRatePct / 100.0,
                    guestWaterCount,
                    npcWaterCount,
                ) * 100.0
                Text(
                    text = stringResource(R.string.flower_workbench_base_rate_fmt, baseRatePct, effectivePct),
                    style = MaterialTheme.typography.labelMedium,
                )
                Slider(
                    value = baseRatePct.toFloat().coerceIn(5f, 65f),
                    onValueChange = { v ->
                        val snapped = (kotlin.math.round(v * 10.0) / 10.0).coerceIn(5.0, 65.0)
                        onBaseRatePctChange(snapped)
                    },
                    valueRange = 5f..65f,
                )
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
                    val placement = solvedBundle.placementLayout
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
                    Spacer(Modifier.height(4.dp))
                    Text(
                        text = stringResource(
                            R.string.flower_workbench_empirical_detail_fmt,
                            y.effectiveTargetAttempts,
                            eval.targetJudgments,
                            y.expectedCloneYield,
                            y.expectedTotalOffspring,
                            y.newColorShare * 100.0,
                            (1.0 - y.newColorShare) * 100.0,
                        ),
                        style = MaterialTheme.typography.bodySmall,
                        color = MaterialTheme.colorScheme.onSurfaceVariant,
                    )
                    if (eval.invalidNeighborPairs > 0) {
                        Spacer(Modifier.height(4.dp))
                        Text(
                            text = stringResource(
                                R.string.flower_workbench_invalid_neighbors_hint_fmt,
                                eval.invalidNeighborPairs,
                            ),
                            style = MaterialTheme.typography.bodySmall,
                            color = MaterialTheme.colorScheme.tertiary,
                        )
                    }
                    if (placement.wasTrimmed) {
                        Spacer(Modifier.height(4.dp))
                        Text(
                            text = stringResource(
                                R.string.flower_workbench_placement_trimmed_fmt,
                                placement.originalRows,
                                placement.originalCols,
                                placement.rows,
                                placement.cols,
                            ),
                            style = MaterialTheme.typography.bodySmall,
                            color = MaterialTheme.colorScheme.primary,
                        )
                    } else if (!placement.fitsPlacementLimit) {
                        Spacer(Modifier.height(4.dp))
                        Text(
                            text = stringResource(
                                R.string.flower_workbench_placement_exceeds_fmt,
                                placement.rows,
                                placement.cols,
                            ),
                            style = MaterialTheme.typography.bodySmall,
                            color = MaterialTheme.colorScheme.error,
                        )
                    }
                    if (eval.byproductJudgments > 0) {
                        Spacer(Modifier.height(4.dp))
                        Text(
                            text = stringResource(R.string.flower_workbench_byproduct_warning_fmt, eval.byproductJudgments),
                            style = MaterialTheme.typography.bodySmall,
                            color = MaterialTheme.colorScheme.error,
                        )
                    }
                    Spacer(Modifier.height(10.dp))

                    // 自由地形模式：画布笔刷（障碍笔刷 vs 手工种花）与清空花田/清空障碍操作条
                    if (spaceMode == SpaceMode.CUSTOM) {
                        val familyColors = remember(selectedFamily) {
                            FlowerCatalog.getFamilyColorTiers(selectedFamily).map { it.first }
                        }
                        Surface(
                            modifier = Modifier.fillMaxWidth(),
                            shape = RoundedCornerShape(10.dp),
                            color = MaterialTheme.colorScheme.surface,
                            border = BorderStroke(1.dp, MaterialTheme.colorScheme.outlineVariant),
                        ) {
                            Column(
                                modifier = Modifier.fillMaxWidth().padding(10.dp),
                                verticalArrangement = Arrangement.spacedBy(8.dp),
                            ) {
                                Row(
                                    modifier = Modifier.fillMaxWidth(),
                                    horizontalArrangement = Arrangement.SpaceBetween,
                                    verticalAlignment = Alignment.CenterVertically,
                                ) {
                                    Text(
                                        text = stringResource(R.string.flower_dye_brush_title),
                                        style = MaterialTheme.typography.labelMedium,
                                        fontWeight = FontWeight.SemiBold,
                                    )
                                    if (isManualMode) {
                                        Text(
                                            text = stringResource(R.string.flower_dye_manual_mode_badge),
                                            style = MaterialTheme.typography.labelSmall,
                                            color = MaterialTheme.colorScheme.primary,
                                            fontWeight = FontWeight.SemiBold,
                                        )
                                    }
                                }
                                FlowRow(
                                    horizontalArrangement = Arrangement.spacedBy(8.dp),
                                    verticalArrangement = Arrangement.spacedBy(4.dp),
                                ) {
                                    FilterChip(
                                        selected = brushMode == GardenBrushMode.OBSTACLE,
                                        onClick = { onBrushModeChange(GardenBrushMode.OBSTACLE) },
                                        leadingIcon = { Icon(Icons.Outlined.Block, null, Modifier.size(16.dp)) },
                                        label = { Text(stringResource(R.string.flower_dye_brush_obstacle)) },
                                    )
                                    FilterChip(
                                        selected = brushMode == GardenBrushMode.PLANT,
                                        onClick = { onBrushModeChange(GardenBrushMode.PLANT) },
                                        leadingIcon = { Icon(Icons.Outlined.LocalFlorist, null, Modifier.size(16.dp)) },
                                        label = { Text(stringResource(R.string.flower_dye_brush_plant)) },
                                    )
                                }
                                if (brushMode == GardenBrushMode.PLANT) {
                                    FlowRow(
                                        horizontalArrangement = Arrangement.spacedBy(6.dp),
                                        verticalArrangement = Arrangement.spacedBy(4.dp),
                                    ) {
                                        FilterChip(
                                            selected = brushColor == null,
                                            onClick = { onBrushColorChange(null) },
                                            label = { Text(stringResource(R.string.flower_dye_brush_eraser)) },
                                        )
                                        familyColors.forEach { color ->
                                            FilterChip(
                                                selected = brushColor == color,
                                                onClick = { onBrushColorChange(color) },
                                                leadingIcon = {
                                                    FlowerVariantBadgeIcon(
                                                        familyId = selectedFamily,
                                                        colorId = color,
                                                        size = 18.dp,
                                                        details = details,
                                                    )
                                                },
                                                label = { Text(FlowerCatalog.getFlowerZhColorName(selectedFamily, color)) },
                                            )
                                        }
                                    }
                                }
                                FlowRow(
                                    horizontalArrangement = Arrangement.spacedBy(8.dp),
                                    verticalArrangement = Arrangement.spacedBy(4.dp),
                                ) {
                                    MaaOutlinedButton(
                                        onClick = onClearGarden,
                                        contentPadding = PaddingValues(horizontal = 10.dp, vertical = 4.dp),
                                    ) {
                                        Icon(Icons.Outlined.DeleteOutline, null, Modifier.size(15.dp))
                                        Spacer(Modifier.width(4.dp))
                                        Text(stringResource(R.string.flower_dye_clear_garden), style = MaterialTheme.typography.labelMedium)
                                    }
                                    MaaOutlinedButton(
                                        onClick = onClearObstacles,
                                        enabled = blockedCells.isNotEmpty(),
                                        contentPadding = PaddingValues(horizontal = 10.dp, vertical = 4.dp),
                                    ) {
                                        Text(stringResource(R.string.flower_dye_clear_obstacles), style = MaterialTheme.typography.labelMedium)
                                    }
                                    if (isManualMode) {
                                        TextButton(onClick = onRestoreAutoLayout) {
                                            Text(stringResource(R.string.flower_dye_restore_auto))
                                        }
                                    }
                                }
                            }
                        }
                        Spacer(Modifier.height(10.dp))
                    }

                    // 区块承载参考进度条（133 株 / 10,000 负载）
                    ChunkCapacityReferenceBar(plantedCount = eval.plantedCount)
                    Spacer(Modifier.height(10.dp))

                    // Garden Grid (PR #1638: uses trimmed placement layout when outer empty border removed)
                    Column(
                        modifier = Modifier
                            .fillMaxWidth()
                            .horizontalScroll(rememberScrollState()),
                        verticalArrangement = Arrangement.spacedBy(4.dp),
                    ) {
                        for (r in 0 until placement.rows) {
                            Row(horizontalArrangement = Arrangement.spacedBy(4.dp)) {
                                for (c in 0 until placement.cols) {
                                    val idx = r * placement.cols + c
                                    val isBlocked = placement.obstacles.getOrElse(idx) { false }
                                    val cell = placement.cells.getOrNull(idx)
                                    val comp = eval.spawnCompetition.getOrElse(idx) { 0 }
                                    val isSpawn = cell == null && !isBlocked && comp > 0
                                    GardenGridCell(
                                        cell = cell,
                                        isBlocked = isBlocked,
                                        isSpawn = isSpawn,
                                        onClick = { onCellTap(r, c) },
                                    )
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

                    // PR #1796：每日共享品质限额试算（默认社区暂定 [10, 10, 8, 6]）
                    val activeQualities = remember(y.byQuality) {
                        y.byQuality.filter { it.hasTargetGrade || it.expectedTotal > 1e-9 }
                    }
                    if (activeQualities.isNotEmpty()) {
                        var capMode by remember { mutableStateOf(0) } // 0=off, 1=community
                        var usedByGrade by remember { mutableStateOf(listOf(0, 0, 0, 0)) }
                        Spacer(Modifier.height(10.dp))
                        HorizontalDivider()
                        Spacer(Modifier.height(8.dp))
                        Row(
                            modifier = Modifier.fillMaxWidth(),
                            horizontalArrangement = Arrangement.SpaceBetween,
                            verticalAlignment = Alignment.CenterVertically,
                        ) {
                            Text(
                                text = stringResource(R.string.flower_workbench_daily_cap_title),
                                style = MaterialTheme.typography.labelMedium,
                                fontWeight = FontWeight.SemiBold,
                            )
                            FilterChip(
                                selected = capMode == 1,
                                onClick = { capMode = if (capMode == 1) 0 else 1 },
                                label = {
                                    Text(
                                        stringResource(
                                            if (capMode == 1) R.string.flower_workbench_daily_cap_community
                                            else R.string.flower_workbench_daily_cap_off,
                                        ),
                                    )
                                },
                            )
                        }
                        if (capMode == 1) {
                            Column(verticalArrangement = Arrangement.spacedBy(6.dp)) {
                                activeQualities.forEach { qb ->
                                    val limit = FlowerBoardAndJournal.COMMUNITY_DAILY_CAPS[qb.qualityIndex]
                                    val used = usedByGrade[qb.qualityIndex]
                                    val capped = FlowerBoardAndJournal.cappedSharedYield(
                                        pmfTotal = qb.pmfTotal,
                                        targetMassByTotal = qb.targetMassByTotal,
                                        limit = limit,
                                        used = used,
                                    )
                                    val gradeName = when (qb.qualityIndex) {
                                        0 -> stringResource(R.string.flower_workbench_grade_common)
                                        1 -> stringResource(R.string.flower_workbench_grade_blue)
                                        2 -> stringResource(R.string.flower_workbench_grade_purple)
                                        else -> stringResource(R.string.flower_workbench_grade_gold)
                                    }
                                    Row(
                                        modifier = Modifier.fillMaxWidth(),
                                        horizontalArrangement = Arrangement.SpaceBetween,
                                        verticalAlignment = Alignment.CenterVertically,
                                    ) {
                                        Column(modifier = Modifier.weight(1f)) {
                                            Text(
                                                text = stringResource(
                                                    R.string.flower_workbench_daily_cap_row_fmt,
                                                    gradeName,
                                                    limit,
                                                    capped.cappedTarget,
                                                    capped.cappedTotal,
                                                    capped.hit * 100.0,
                                                ),
                                                style = MaterialTheme.typography.bodySmall,
                                            )
                                        }
                                        StepperControl(
                                            label = stringResource(R.string.flower_workbench_daily_cap_used),
                                            value = used,
                                            min = 0,
                                            max = limit,
                                            onChange = { nextUsed ->
                                                usedByGrade = usedByGrade.toMutableList().also {
                                                    it[qb.qualityIndex] = nextUsed.coerceIn(0, limit)
                                                }
                                            },
                                        )
                                    }
                                }
                            }
                        }
                    }

                    Spacer(Modifier.height(12.dp))
                    val placementReady = placement.fitsPlacementLimit && eval.plantedCount > 0
                    if (canLaunchPlacement) {
                        MaaButton(
                            onClick = onLaunchPlacement,
                            enabled = placementReady,
                            modifier = Modifier.fillMaxWidth(),
                        ) {
                            Icon(Icons.Outlined.PlayArrow, contentDescription = null, modifier = Modifier.size(18.dp))
                            Spacer(Modifier.width(8.dp))
                            Text(stringResource(R.string.flower_dye_launch_placement))
                        }
                        if (eval.plantedCount == 0) {
                            Spacer(Modifier.height(4.dp))
                            Text(
                                text = stringResource(R.string.flower_dye_launch_placement_disabled_empty),
                                style = MaterialTheme.typography.labelSmall,
                                color = MaterialTheme.colorScheme.onSurfaceVariant,
                            )
                        }
                        Spacer(Modifier.height(8.dp))
                        MaaOutlinedButton(
                            onClick = onCopyPlacementJson,
                            enabled = eval.plantedCount > 0,
                            modifier = Modifier.fillMaxWidth(),
                        ) {
                            Icon(Icons.Outlined.ContentCopy, contentDescription = null, modifier = Modifier.size(18.dp))
                            Spacer(Modifier.width(8.dp))
                            Text(stringResource(R.string.flower_workbench_copy_placement_json))
                        }
                    } else {
                        MaaButton(
                            onClick = onCopyPlacementJson,
                            enabled = eval.plantedCount > 0,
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
}

/** 计算排阵模拟格子的花色描边：极亮色与暗色主题下的极暗色自动兜底对比度。 */
internal fun resolveGardenSwatchBorderColor(
    swatch: FlowerColorSwatch,
    isDarkSurface: Boolean,
    outlineColor: Color,
): Color {
    val baseColor = Color(swatch.bgHex)
    if (baseColor.luminance() > 0.85f) {
        return outlineColor.copy(alpha = 0.55f)
    }
    if (isDarkSurface && baseColor.luminance() < 0.15f) {
        val accentColor = swatch.accentHex?.let(::Color)
        return if (accentColor != null && accentColor.luminance() >= 0.15f) {
            accentColor.copy(alpha = 0.78f)
        } else {
            outlineColor.copy(alpha = 0.65f)
        }
    }
    return baseColor.copy(alpha = 0.72f)
}

/** 排阵模拟单个格子：已种植格保留色板淡底并渲染真实花朵图标，离线无缝回退为实色块与 2 字色名。 */
@Composable
private fun GardenGridCell(
    cell: FlowerPlantCell?,
    isBlocked: Boolean,
    isSpawn: Boolean,
    onClick: () -> Unit,
) {
    val swatch = remember(cell) { cell?.let { FlowerCatalog.getSwatch(it.color) } }
    val shape = RoundedCornerShape(7.dp)
    val bgBrush = when {
        isBlocked -> SolidColor(MaterialTheme.colorScheme.surfaceVariant)
        swatch != null -> flowerSwatchBrush(swatch = swatch, alpha = 0.28f)
        isSpawn -> SolidColor(MaterialTheme.colorScheme.primaryContainer.copy(alpha = 0.45f))
        else -> SolidColor(MaterialTheme.colorScheme.surface)
    }
    val isDarkSurface = MaterialTheme.colorScheme.surface.luminance() < 0.5f
    val borderColor = when {
        isBlocked -> MaterialTheme.colorScheme.outline
        swatch != null -> resolveGardenSwatchBorderColor(
            swatch = swatch,
            isDarkSurface = isDarkSurface,
            outlineColor = MaterialTheme.colorScheme.outline,
        )
        isSpawn -> MaterialTheme.colorScheme.primary
        else -> MaterialTheme.colorScheme.outlineVariant
    }

    Box(
        modifier = Modifier
            .size(42.dp)
            .clip(shape)
            .background(bgBrush)
            .border(1.dp, borderColor, shape)
            .clickable(onClick = onClick),
        contentAlignment = Alignment.Center,
    ) {
        if (cell != null && swatch != null && !isBlocked) {
            val colorNameZh = remember(cell) {
                FlowerCatalog.getFlowerZhColorName(cell.family, cell.color)
            }
            val fullName = remember(cell) {
                FlowerCatalog.getFlowerIconName(cell.family, cell.color)
            }
            HandbookFlowerIcon(
                familyId = cell.family.id,
                familyNameZh = cell.family.zhName,
                colorId = cell.color.id,
                colorNameZh = colorNameZh,
                size = 26.dp,
                contentDescription = fullName,
                fallback = {
                    // 离线或加载中时用实色色板承托原版高对比度 2 字色名，避免淡底配白字不可读且在大字号下留足边距
                    Box(
                        modifier = Modifier
                            .requiredSize(34.dp)
                            .clip(RoundedCornerShape(5.dp))
                            .background(flowerSwatchBrush(swatch = swatch, alpha = 1f)),
                        contentAlignment = Alignment.Center,
                    ) {
                        Text(
                            text = colorNameZh.take(2),
                            fontSize = 11.sp,
                            fontWeight = FontWeight.Bold,
                            color = Color(swatch.fgHex),
                            maxLines = 1,
                            overflow = TextOverflow.Clip,
                        )
                    }
                },
            )
        } else {
            val label = when {
                isBlocked -> "×"
                isSpawn -> "·"
                else -> ""
            }
            Text(
                text = label,
                fontSize = 12.sp,
                fontWeight = FontWeight.Normal,
                color = MaterialTheme.colorScheme.onSurface,
                maxLines = 1,
                overflow = TextOverflow.Clip,
            )
        }
    }
}

@Composable
internal fun StockTabContent(
    selectedFamily: FlowerFamilyId,
    onSelectFamily: (FlowerFamilyId) -> Unit,
    inventory: Map<String, Int>,
    details: Map<String, FlowerDetailEntry>,
    onUpdateInventory: (FlowerFamilyId, FlowerColorId, Int) -> Unit,
    onImportScanJson: (String) -> Unit,
    onOpenRecipeInPlanner: (FlowerRecipe) -> Unit,
) {
    val recommendations = remember(inventory) {
        FlowerBoardAndJournal.buildBreedRecommendations(inventory).take(8)
    }
    val shopKeys = remember(details) { FlowerCatalog.shopFlowerKeys(details) }
    val groupedTiers = remember(selectedFamily) {
        FlowerCatalog.getFamilyColorTiers(selectedFamily)
            .groupBy { it.second }
            .toSortedMap()
    }
    var showImportDialog by remember { mutableStateOf(false) }

    LazyColumn(
        modifier = Modifier.fillMaxSize(),
        contentPadding = PaddingValues(16.dp),
        verticalArrangement = Arrangement.spacedBy(12.dp),
    ) {
        item {
            MaaOutlinedButton(
                onClick = { showImportDialog = true },
                modifier = Modifier.fillMaxWidth(),
            ) {
                Text(stringResource(R.string.flower_workbench_scan_import_action))
            }
        }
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
                            horizontalArrangement = Arrangement.spacedBy(10.dp),
                            verticalAlignment = Alignment.CenterVertically,
                        ) {
                            FlowerVariantBadgeIcon(
                                familyId = rec.family,
                                colorId = rec.result,
                                size = 32.dp,
                                details = details,
                            )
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
                FlowerFamilySelectorChips(
                    selectedFamily = selectedFamily,
                    onSelectFamily = onSelectFamily,
                    details = details,
                )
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
                        val isShop = key in shopKeys
                        val qty = inventory[key] ?: 0
                        val hasStock = qty > 0 || isShop
                        Row(
                            modifier = Modifier
                                .fillMaxWidth()
                                .padding(vertical = 4.dp),
                            horizontalArrangement = Arrangement.SpaceBetween,
                            verticalAlignment = Alignment.CenterVertically,
                        ) {
                            Row(
                                modifier = Modifier.weight(1f),
                                verticalAlignment = Alignment.CenterVertically,
                                horizontalArrangement = Arrangement.spacedBy(10.dp),
                            ) {
                                FlowerVariantBadgeIcon(
                                    familyId = selectedFamily,
                                    colorId = colorId,
                                    size = 32.dp,
                                    dimmed = !hasStock,
                                    details = details,
                                )
                                Column(verticalArrangement = Arrangement.spacedBy(2.dp)) {
                                    Text(
                                        text = FlowerCatalog.getFlowerZhColorName(selectedFamily, colorId),
                                        style = MaterialTheme.typography.bodyMedium,
                                        fontWeight = if (hasStock) FontWeight.Medium else FontWeight.Normal,
                                        color = if (hasStock) {
                                            MaterialTheme.colorScheme.onSurface
                                        } else {
                                            MaterialTheme.colorScheme.onSurfaceVariant
                                        },
                                    )
                                    if (isShop) {
                                        Surface(
                                            shape = RoundedCornerShape(6.dp),
                                            color = MaterialTheme.colorScheme.secondaryContainer,
                                        ) {
                                            Text(
                                                text = stringResource(R.string.flower_dye_shop_unlimited_badge),
                                                style = MaterialTheme.typography.labelSmall,
                                                fontWeight = FontWeight.SemiBold,
                                                color = MaterialTheme.colorScheme.onSecondaryContainer,
                                                modifier = Modifier.padding(horizontal = 6.dp, vertical = 1.dp),
                                            )
                                        }
                                    }
                                }
                            }
                            if (isShop) {
                                Row(
                                    verticalAlignment = Alignment.CenterVertically,
                                    horizontalArrangement = Arrangement.spacedBy(6.dp),
                                ) {
                                    Text(
                                        text = "∞",
                                        style = MaterialTheme.typography.titleMedium,
                                        fontWeight = FontWeight.Bold,
                                        color = MaterialTheme.colorScheme.primary,
                                    )
                                    StepperControl(
                                        label = "",
                                        value = qty,
                                        min = 0,
                                        max = MAX_FLOWER_STOCK,
                                        onChange = { next -> onUpdateInventory(selectedFamily, colorId, next) },
                                    )
                                }
                            } else {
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

    if (showImportDialog) {
        FlowerScanImportDialog(
            onDismiss = { showImportDialog = false },
            onConfirm = { raw ->
                showImportDialog = false
                onImportScanJson(raw)
            },
        )
    }
}

@Composable
internal fun FlowerScanImportDialog(
    onDismiss: () -> Unit,
    onConfirm: (String) -> Unit,
) {
    var payload by remember { mutableStateOf("") }
    AlertDialog(
        onDismissRequest = onDismiss,
        title = { Text(stringResource(R.string.flower_workbench_scan_import_title)) },
        text = {
            Column(verticalArrangement = Arrangement.spacedBy(8.dp)) {
                Text(
                    text = stringResource(R.string.flower_workbench_scan_import_hint),
                    style = MaterialTheme.typography.bodySmall,
                    color = MaterialTheme.colorScheme.onSurfaceVariant,
                )
                OutlinedTextField(
                    value = payload,
                    onValueChange = { payload = it },
                    minLines = 3,
                    maxLines = 6,
                    modifier = Modifier.fillMaxWidth(),
                )
            }
        },
        confirmButton = {
            TextButton(
                onClick = { onConfirm(payload) },
                enabled = payload.isNotBlank(),
            ) {
                Text(stringResource(R.string.flower_workbench_scan_import_confirm))
            }
        },
        dismissButton = {
            TextButton(onClick = onDismiss) {
                Text(stringResource(R.string.flower_workbench_scan_import_cancel))
            }
        },
    )
}

@Composable
internal fun SectionCard(
    title: String,
    leading: (@Composable () -> Unit)? = null,
    content: @Composable () -> Unit,
) {
    Card(
        modifier = Modifier.fillMaxWidth(),
        colors = CardDefaults.cardColors(containerColor = MaterialTheme.colorScheme.surfaceContainerLow),
        border = BorderStroke(1.dp, MaterialTheme.colorScheme.outlineVariant),
    ) {
        Column(modifier = Modifier.padding(14.dp)) {
            Row(
                verticalAlignment = Alignment.CenterVertically,
                horizontalArrangement = Arrangement.spacedBy(8.dp),
            ) {
                if (leading != null) {
                    leading()
                }
                Text(
                    text = title,
                    style = MaterialTheme.typography.titleSmall,
                    fontWeight = FontWeight.SemiBold,
                )
            }
            Spacer(Modifier.height(8.dp))
            content()
        }
    }
}

@Composable
private fun ChunkCapacityReferenceBar(
    plantedCount: Int,
) {
    val totalLoad = plantedCount * FLOWER_LOAD
    val isOverCap = plantedCount > CHUNK_FLOWER_CAP
    val fraction = (plantedCount.toFloat() / CHUNK_FLOWER_CAP.toFloat()).coerceIn(0f, 1f)
    val scheme = MaterialTheme.colorScheme

    Column(verticalArrangement = Arrangement.spacedBy(4.dp)) {
        Row(
            modifier = Modifier.fillMaxWidth(),
            horizontalArrangement = Arrangement.SpaceBetween,
            verticalAlignment = Alignment.CenterVertically,
        ) {
            Text(
                text = stringResource(R.string.flower_dye_chunk_capacity_title_fmt, CHUNK_FLOWER_CAP),
                style = MaterialTheme.typography.labelSmall,
                fontWeight = FontWeight.SemiBold,
                color = if (isOverCap) scheme.error else scheme.onSurfaceVariant,
            )
            Text(
                text = stringResource(
                    R.string.flower_dye_chunk_capacity_detail_fmt,
                    plantedCount,
                    CHUNK_FLOWER_CAP,
                    totalLoad,
                    CHUNK_LOAD_LIMIT,
                ),
                style = MaterialTheme.typography.labelSmall.copy(fontFeatureSettings = "tnum"),
                color = if (isOverCap) scheme.error else scheme.onSurfaceVariant,
            )
        }
        LinearProgressIndicator(
            progress = { fraction },
            color = if (isOverCap) scheme.error else scheme.primary,
            trackColor = scheme.surfaceVariant,
            modifier = Modifier
                .fillMaxWidth()
                .height(6.dp)
                .clip(RoundedCornerShape(3.dp)),
        )
        if (isOverCap) {
            Text(
                text = stringResource(R.string.flower_dye_chunk_capacity_exceeded_fmt, plantedCount, CHUNK_FLOWER_CAP),
                style = MaterialTheme.typography.labelSmall,
                color = scheme.error,
            )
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
