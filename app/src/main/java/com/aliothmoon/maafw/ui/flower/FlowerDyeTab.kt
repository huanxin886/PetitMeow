package com.aliothmoon.maafw.ui.flower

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
import androidx.compose.foundation.layout.heightIn
import androidx.compose.foundation.layout.padding
import androidx.compose.foundation.layout.size
import androidx.compose.foundation.layout.width
import androidx.compose.foundation.lazy.LazyColumn
import androidx.compose.foundation.rememberScrollState
import androidx.compose.foundation.shape.CircleShape
import androidx.compose.foundation.shape.RoundedCornerShape
import androidx.compose.material.icons.Icons
import androidx.compose.material.icons.outlined.Close
import androidx.compose.material.icons.outlined.Search
import androidx.compose.material.icons.outlined.SwapHoriz
import androidx.compose.material3.FilterChip
import androidx.compose.material3.HorizontalDivider
import androidx.compose.material3.Icon
import androidx.compose.material3.IconButton
import androidx.compose.material3.MaterialTheme
import androidx.compose.material3.OutlinedTextField
import androidx.compose.material3.Surface
import androidx.compose.material3.Text
import androidx.compose.material3.TextButton
import androidx.compose.runtime.Composable
import androidx.compose.runtime.LaunchedEffect
import androidx.compose.runtime.getValue
import androidx.compose.runtime.mutableIntStateOf
import androidx.compose.runtime.mutableStateOf
import androidx.compose.runtime.remember
import androidx.compose.runtime.setValue
import androidx.compose.ui.Alignment
import androidx.compose.ui.Modifier
import androidx.compose.ui.draw.alpha
import androidx.compose.ui.draw.clip
import androidx.compose.ui.graphics.Color
import androidx.compose.ui.graphics.luminance
import androidx.compose.ui.res.stringResource
import androidx.compose.ui.text.font.FontWeight
import androidx.compose.ui.text.style.TextAlign
import androidx.compose.ui.text.style.TextOverflow
import androidx.compose.ui.unit.Dp
import androidx.compose.ui.unit.dp
import com.aliothmoon.maafw.R
import com.aliothmoon.maafw.flower.DyeColor
import com.aliothmoon.maafw.flower.DyeFlower
import com.aliothmoon.maafw.flower.DyeFlowerOrder
import com.aliothmoon.maafw.flower.DyeRecipe
import com.aliothmoon.maafw.flower.FlowerCatalog
import com.aliothmoon.maafw.flower.FlowerColorId
import com.aliothmoon.maafw.flower.FlowerDetailEntry
import com.aliothmoon.maafw.flower.FlowerDyeCatalog
import com.aliothmoon.maafw.flower.FlowerFamilyId

private enum class DyeLookupMode(@param:StringRes val labelRes: Int) {
    MATRIX(R.string.flower_dye_mode_matrix),
    BY_TARGET(R.string.flower_dye_mode_by_target),
    BY_FLOWER(R.string.flower_dye_mode_by_flower),
}

@StringRes
internal fun dyeColorLabelRes(color: DyeColor): Int = when (color) {
    DyeColor.WHITE -> R.string.flower_dye_color_white
    DyeColor.RED -> R.string.flower_dye_color_red
    DyeColor.PINK -> R.string.flower_dye_color_pink
    DyeColor.PURPLE -> R.string.flower_dye_color_purple
    DyeColor.BLUE -> R.string.flower_dye_color_blue
    DyeColor.CYAN -> R.string.flower_dye_color_cyan
    DyeColor.GREEN -> R.string.flower_dye_color_green
    DyeColor.YELLOW -> R.string.flower_dye_color_yellow
    DyeColor.ORANGE -> R.string.flower_dye_color_orange
    DyeColor.BLACK -> R.string.flower_dye_color_black
}

/**
 * 花朵工作台第 4 Tab：花卉染色矩阵与染发双向速查（对齐上游 PR #1341）。
 * 支持「对照表（10×10 矩阵 + 6 档发色色卡筛选）」「按发色查」「按花朵查」三种视图。
 */
@OptIn(ExperimentalLayoutApi::class)
@Composable
internal fun FlowerDyeTabContent(
    details: Map<String, FlowerDetailEntry>,
    initialFlowerSourceId: String? = null,
    lookupRevision: Int = 0,
    onJumpToFlowerHandbook: (FlowerFamilyId, FlowerColorId) -> Unit,
) {
    var mode by remember { mutableStateOf(if (initialFlowerSourceId != null) DyeLookupMode.BY_FLOWER else DyeLookupMode.MATRIX) }
    var matrixFilterColor by remember { mutableStateOf<DyeColor?>(null) }
    var selectedMatrixRecipe by remember { mutableStateOf<DyeRecipe?>(null) }
    var targetColor by remember { mutableStateOf(DyeColor.WHITE) }
    var slotFirst by remember {
        mutableStateOf(initialFlowerSourceId?.let { FlowerDyeCatalog.getDyeFlower(it, details) })
    }
    var slotSecond by remember { mutableStateOf<DyeFlower?>(null) }
    var activePickerSlot by remember { mutableIntStateOf(if (initialFlowerSourceId != null) -1 else 0) }

    LaunchedEffect(initialFlowerSourceId, lookupRevision) {
        if (initialFlowerSourceId != null) {
            val found = FlowerDyeCatalog.getDyeFlower(initialFlowerSourceId, details)
            if (found != null) {
                mode = DyeLookupMode.BY_FLOWER
                slotFirst = found
                slotSecond = null
                activePickerSlot = -1
            }
        }
    }

    LazyColumn(
        modifier = Modifier.fillMaxSize(),
        contentPadding = PaddingValues(16.dp),
        verticalArrangement = Arrangement.spacedBy(12.dp),
    ) {
        item(key = "dye_mode_header") {
            SectionCard(title = stringResource(R.string.flower_dye_tab_title)) {
                FlowRow(
                    horizontalArrangement = Arrangement.spacedBy(8.dp),
                    verticalArrangement = Arrangement.spacedBy(4.dp),
                ) {
                    DyeLookupMode.entries.forEach { m ->
                        FilterChip(
                            selected = mode == m,
                            onClick = { mode = m },
                            label = { Text(stringResource(m.labelRes)) },
                        )
                    }
                }
                Spacer(Modifier.height(6.dp))
                Text(
                    text = stringResource(
                        if (mode == DyeLookupMode.MATRIX) R.string.flower_dye_chart_hint
                        else R.string.flower_dye_lookup_hint,
                    ),
                    style = MaterialTheme.typography.bodySmall,
                    color = MaterialTheme.colorScheme.onSurfaceVariant,
                )
            }
        }

        when (mode) {
            DyeLookupMode.MATRIX -> {
                item(key = "dye_matrix_card") {
                    DyeMatrixSectionCard(
                        filterColor = matrixFilterColor,
                        selectedRecipe = selectedMatrixRecipe,
                        onClearFilter = { matrixFilterColor = null },
                        onSelectCell = { recipe ->
                            if (selectedMatrixRecipe?.a == recipe.a && selectedMatrixRecipe?.b == recipe.b) {
                                selectedMatrixRecipe = null
                            } else {
                                if (matrixFilterColor != null && matrixFilterColor != recipe.result) {
                                    matrixFilterColor = null
                                }
                                selectedMatrixRecipe = recipe
                            }
                        },
                    )
                }

                selectedMatrixRecipe?.let { recipe ->
                    item(key = "dye_matrix_detail_${recipe.a.id}_${recipe.b.id}") {
                        DyeRecipeCard(
                            recipe = recipe,
                            details = details,
                            onDismiss = { selectedMatrixRecipe = null },
                            onFlowerClick = { f -> onJumpToFlowerHandbook(f.family, f.color) },
                        )
                    }
                }

                item(key = "dye_palette_card") {
                    DyeShadePaletteCard(
                        activeColor = matrixFilterColor,
                        onToggleColor = { c ->
                            matrixFilterColor = if (matrixFilterColor == c) null else c
                            selectedMatrixRecipe = null
                        },
                    )
                }
            }

            DyeLookupMode.BY_TARGET -> {
                item(key = "dye_target_selector") {
                    SectionCard(title = stringResource(R.string.flower_dye_mode_by_target)) {
                        FlowRow(
                            horizontalArrangement = Arrangement.spacedBy(8.dp),
                            verticalArrangement = Arrangement.spacedBy(6.dp),
                        ) {
                            FlowerDyeCatalog.DYE_COLORS.forEach { color ->
                                FilterChip(
                                    selected = targetColor == color,
                                    onClick = { targetColor = color },
                                    leadingIcon = { DyeColorDot(color = color, size = 12.dp) },
                                    label = { Text(stringResource(dyeColorLabelRes(color))) },
                                )
                            }
                        }
                        Spacer(Modifier.height(8.dp))
                        DyeSixShadesBar(color = targetColor, height = 18.dp)
                    }
                }

                item(key = "dye_original_flowers_${targetColor.id}") {
                    DyeFlowerListCard(
                        color = targetColor,
                        details = details,
                        originalMode = true,
                        onFlowerClick = { f -> onJumpToFlowerHandbook(f.family, f.color) },
                    )
                }

                val targetRecipes = FlowerDyeCatalog.getDyeRecipesByTarget(targetColor)
                item(key = "dye_target_summary_${targetColor.id}") {
                    Text(
                        text = stringResource(
                            R.string.flower_dye_summary_fmt,
                            stringResource(dyeColorLabelRes(targetColor)),
                            targetRecipes.size,
                        ),
                        style = MaterialTheme.typography.titleSmall,
                        fontWeight = FontWeight.SemiBold,
                    )
                }

                targetRecipes.forEach { recipe ->
                    item(key = "dye_target_recipe_${recipe.a.id}_${recipe.b.id}") {
                        DyeRecipeCard(
                            recipe = recipe,
                            details = details,
                            onDismiss = null,
                            onFlowerClick = { f -> onJumpToFlowerHandbook(f.family, f.color) },
                        )
                    }
                }
            }

            DyeLookupMode.BY_FLOWER -> {
                item(key = "dye_by_flower_slots") {
                    DyeByFlowerSection(
                        slotFirst = slotFirst,
                        slotSecond = slotSecond,
                        activePickerSlot = activePickerSlot,
                        details = details,
                        onTogglePicker = { slotIdx ->
                            activePickerSlot = if (activePickerSlot == slotIdx) -1 else slotIdx
                        },
                        onClearSlot = { slotIdx ->
                            if (slotIdx == 0) slotFirst = null else slotSecond = null
                            activePickerSlot = slotIdx
                        },
                        onSwapSlots = {
                            val prevFirst = slotFirst
                            slotFirst = slotSecond
                            slotSecond = prevFirst
                            activePickerSlot = -1
                        },
                        onPickFlower = { slotIdx, flower ->
                            if (slotIdx == 0) slotFirst = flower else slotSecond = flower
                            activePickerSlot = -1
                        },
                        onFlowerDetailClick = { f -> onJumpToFlowerHandbook(f.family, f.color) },
                    )
                }

                val activeFirst = slotFirst ?: slotSecond
                val activeSecond = if (slotFirst != null) slotSecond else null
                if (activeFirst != null) {
                    val matchedRecipes = FlowerDyeCatalog.getDyeResultsByFlowers(
                        firstSourceId = activeFirst.sourceId,
                        secondSourceId = activeSecond?.sourceId,
                    )
                    item(key = "dye_by_flower_results_header") {
                        Text(
                            text = stringResource(
                                if (matchedRecipes.isNotEmpty()) R.string.flower_dye_results_title
                                else R.string.flower_dye_no_recipes,
                            ),
                            style = MaterialTheme.typography.titleSmall,
                            fontWeight = FontWeight.SemiBold,
                        )
                    }
                    matchedRecipes.forEach { recipe ->
                        // 保持槽位输入顺序，单槽场景也让已选花色显示在左侧。
                        val inOrder = (slotFirst == null || recipe.a in slotFirst!!.colors) &&
                            (slotSecond == null || recipe.b in slotSecond!!.colors)
                        val oriented = if (inOrder) recipe else DyeRecipe(recipe.b, recipe.a, recipe.result)
                        item(key = "dye_pair_res_${recipe.a.id}_${recipe.b.id}") {
                            Surface(
                                modifier = Modifier.fillMaxWidth(),
                                shape = RoundedCornerShape(12.dp),
                                color = MaterialTheme.colorScheme.surfaceContainerLow,
                                border = BorderStroke(1.dp, MaterialTheme.colorScheme.outlineVariant),
                            ) {
                                Box(modifier = Modifier.padding(12.dp)) {
                                    DyeFormulaRow(recipe = oriented)
                                }
                            }
                        }
                    }
                }
            }
        }
    }
}

@Composable
private fun DyeMatrixSectionCard(
    filterColor: DyeColor?,
    selectedRecipe: DyeRecipe?,
    onClearFilter: () -> Unit,
    onSelectCell: (DyeRecipe) -> Unit,
) {
    val scheme = MaterialTheme.colorScheme
    val filteredCount = remember(filterColor) {
        filterColor?.let { FlowerDyeCatalog.getDyeRecipesByTarget(it).size } ?: 0
    }
    SectionCard(title = stringResource(R.string.flower_dye_chart_title)) {
        Row(
            modifier = Modifier.fillMaxWidth(),
            horizontalArrangement = Arrangement.SpaceBetween,
            verticalAlignment = Alignment.CenterVertically,
        ) {
            if (filterColor != null) {
                FilterChip(
                    selected = true,
                    onClick = onClearFilter,
                    leadingIcon = { DyeColorDot(color = filterColor, size = 12.dp) },
                    trailingIcon = { Icon(Icons.Outlined.Close, contentDescription = null, modifier = Modifier.size(14.dp)) },
                    label = {
                        Text(
                            stringResource(
                                R.string.flower_dye_summary_fmt,
                                stringResource(dyeColorLabelRes(filterColor)),
                                filteredCount,
                            ),
                        )
                    },
                )
            } else {
                Text(
                    text = stringResource(R.string.flower_dye_pair_count_fmt, FlowerDyeCatalog.RECIPES.size),
                    style = MaterialTheme.typography.labelMedium,
                    color = scheme.onSurfaceVariant,
                )
            }
        }
        Spacer(Modifier.height(8.dp))

        val headerWidth = 56.dp
        val cellWidth = 50.dp
        val cellHeight = 36.dp

        Column(
            modifier = Modifier
                .fillMaxWidth()
                .horizontalScroll(rememberScrollState()),
            verticalArrangement = Arrangement.spacedBy(3.dp),
        ) {
            // 列头
            Row(horizontalArrangement = Arrangement.spacedBy(3.dp), verticalAlignment = Alignment.CenterVertically) {
                Box(
                    modifier = Modifier.width(headerWidth).height(cellHeight),
                    contentAlignment = Alignment.Center,
                ) {
                    Text(
                        text = stringResource(R.string.flower_dye_material_label),
                        style = MaterialTheme.typography.labelSmall,
                        color = scheme.onSurfaceVariant,
                        maxLines = 1,
                        overflow = TextOverflow.Ellipsis,
                    )
                }
                FlowerDyeCatalog.DYE_COLORS.forEach { colColor ->
                    val isAxisActive = selectedRecipe?.b == colColor
                    DyeMatrixAxisCell(
                        color = colColor,
                        active = isAxisActive,
                        width = cellWidth,
                        height = cellHeight,
                    )
                }
            }

            // 10 行交叉矩阵
            FlowerDyeCatalog.DYE_COLORS.forEach { rowColor ->
                Row(horizontalArrangement = Arrangement.spacedBy(3.dp), verticalAlignment = Alignment.CenterVertically) {
                    DyeMatrixAxisCell(
                        color = rowColor,
                        active = selectedRecipe?.a == rowColor,
                        width = headerWidth,
                        height = cellHeight,
                    )
                    FlowerDyeCatalog.DYE_COLORS.forEach { colColor ->
                        val result = FlowerDyeCatalog.getDyeResult(rowColor, colColor)
                        if (result == null) {
                            Box(
                                modifier = Modifier
                                    .width(cellWidth)
                                    .height(cellHeight)
                                    .clip(RoundedCornerShape(6.dp))
                                    .background(scheme.surfaceVariant.copy(alpha = 0.35f)),
                                contentAlignment = Alignment.Center,
                            ) {
                                Text("—", style = MaterialTheme.typography.labelSmall, color = scheme.onSurfaceVariant)
                            }
                        } else {
                            val recipe = DyeRecipe(rowColor, colColor, result)
                            val isSelected = selectedRecipe?.a == rowColor && selectedRecipe.b == colColor
                            val matchesFilter = filterColor == null || filterColor == result
                            val swatchColor = Color(result.swatchHex)
                            val cellAlpha = if (matchesFilter || isSelected) 1f else 0.25f
                            val textColor = if (swatchColor.luminance() > 0.52f) Color(0xFF1F242D) else Color.White

                            Box(
                                modifier = Modifier
                                    .width(cellWidth)
                                    .height(cellHeight)
                                    .alpha(cellAlpha)
                                    .clip(RoundedCornerShape(6.dp))
                                    .background(swatchColor.copy(alpha = if (isSelected) 0.96f else 0.78f))
                                    .border(
                                        width = if (isSelected) 2.dp else 0.75.dp,
                                        color = if (isSelected) scheme.primary else scheme.outline.copy(alpha = 0.4f),
                                        shape = RoundedCornerShape(6.dp),
                                    )
                                    .clickable { onSelectCell(recipe) },
                                contentAlignment = Alignment.Center,
                            ) {
                                Text(
                                    text = stringResource(dyeColorLabelRes(result)),
                                    style = MaterialTheme.typography.labelSmall,
                                    fontWeight = if (isSelected) FontWeight.Bold else FontWeight.Medium,
                                    color = textColor,
                                    maxLines = 1,
                                    textAlign = TextAlign.Center,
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
private fun DyeMatrixAxisCell(
    color: DyeColor,
    active: Boolean,
    width: Dp,
    height: Dp,
) {
    val scheme = MaterialTheme.colorScheme
    Surface(
        modifier = Modifier.width(width).height(height),
        shape = RoundedCornerShape(6.dp),
        color = if (active) scheme.primaryContainer else scheme.surfaceContainerHigh,
        border = BorderStroke(if (active) 1.5.dp else 0.5.dp, if (active) scheme.primary else scheme.outlineVariant),
    ) {
        Row(
            modifier = Modifier.padding(horizontal = 4.dp),
            verticalAlignment = Alignment.CenterVertically,
            horizontalArrangement = Arrangement.spacedBy(3.dp, Alignment.CenterHorizontally),
        ) {
            DyeColorDot(color = color, size = 9.dp)
            Text(
                text = stringResource(dyeColorLabelRes(color)),
                style = MaterialTheme.typography.labelSmall,
                fontWeight = if (active) FontWeight.Bold else FontWeight.Medium,
                color = if (active) scheme.onPrimaryContainer else scheme.onSurface,
                maxLines = 1,
            )
        }
    }
}

@Composable
private fun DyeShadePaletteCard(
    activeColor: DyeColor?,
    onToggleColor: (DyeColor) -> Unit,
) {
    val scheme = MaterialTheme.colorScheme
    SectionCard(title = stringResource(R.string.flower_dye_palette_title)) {
        Text(
            text = stringResource(R.string.flower_dye_palette_hint),
            style = MaterialTheme.typography.bodySmall,
            color = scheme.onSurfaceVariant,
        )
        Spacer(Modifier.height(8.dp))
        Column(verticalArrangement = Arrangement.spacedBy(6.dp)) {
            FlowerDyeCatalog.DYE_COLORS.forEach { color ->
                val selected = activeColor == color
                Surface(
                    modifier = Modifier
                        .fillMaxWidth()
                        .clip(RoundedCornerShape(10.dp))
                        .clickable { onToggleColor(color) },
                    shape = RoundedCornerShape(10.dp),
                    color = if (selected) scheme.primaryContainer.copy(alpha = 0.55f) else scheme.surface,
                    border = BorderStroke(if (selected) 1.5.dp else 0.75.dp, if (selected) scheme.primary else scheme.outlineVariant),
                ) {
                    Row(
                        modifier = Modifier
                            .fillMaxWidth()
                            .padding(horizontal = 10.dp, vertical = 8.dp),
                        verticalAlignment = Alignment.CenterVertically,
                        horizontalArrangement = Arrangement.spacedBy(10.dp),
                    ) {
                        DyeColorChip(color = color, modifier = Modifier.width(66.dp))
                        DyeSixShadesBar(color = color, height = 20.dp, modifier = Modifier.weight(1f))
                    }
                }
            }
        }
    }
}

@Composable
private fun DyeSixShadesBar(
    color: DyeColor,
    height: Dp,
    modifier: Modifier = Modifier,
) {
    val shades = remember(color) { FlowerDyeCatalog.getDyeShades(color) }
    Row(
        modifier = modifier
            .height(height)
            .clip(RoundedCornerShape(6.dp))
            .border(0.75.dp, MaterialTheme.colorScheme.outlineVariant, RoundedCornerShape(6.dp)),
        horizontalArrangement = Arrangement.spacedBy(1.dp),
    ) {
        shades.forEach { hex ->
            Box(
                modifier = Modifier
                    .weight(1f)
                    .height(height)
                    .background(Color(hex)),
            )
        }
    }
}

@Composable
private fun DyeRecipeCard(
    recipe: DyeRecipe,
    details: Map<String, FlowerDetailEntry>,
    onDismiss: (() -> Unit)?,
    onFlowerClick: (DyeFlower) -> Unit,
) {
    Surface(
        modifier = Modifier.fillMaxWidth(),
        shape = RoundedCornerShape(12.dp),
        color = MaterialTheme.colorScheme.surfaceContainerLow,
        border = BorderStroke(1.dp, MaterialTheme.colorScheme.outlineVariant),
    ) {
        Column(
            modifier = Modifier.fillMaxWidth().padding(12.dp),
            verticalArrangement = Arrangement.spacedBy(10.dp),
        ) {
            Row(
                modifier = Modifier.fillMaxWidth(),
                horizontalArrangement = Arrangement.SpaceBetween,
                verticalAlignment = Alignment.CenterVertically,
            ) {
                DyeFormulaRow(recipe = recipe)
                if (onDismiss != null) {
                    IconButton(onClick = onDismiss, modifier = Modifier.size(28.dp)) {
                        Icon(
                            Icons.Outlined.Close,
                            contentDescription = stringResource(R.string.flower_dye_collapse),
                            modifier = Modifier.size(18.dp),
                        )
                    }
                }
            }
            DyeFlowerListCard(
                color = recipe.a,
                details = details,
                originalMode = false,
                onFlowerClick = onFlowerClick,
            )
            DyeFlowerListCard(
                color = recipe.b,
                details = details,
                originalMode = false,
                onFlowerClick = onFlowerClick,
            )
        }
    }
}

@Composable
private fun DyeFormulaRow(recipe: DyeRecipe) {
    val scheme = MaterialTheme.colorScheme
    Row(
        verticalAlignment = Alignment.CenterVertically,
        horizontalArrangement = Arrangement.spacedBy(6.dp),
    ) {
        DyeColorChip(color = recipe.a)
        Text("+", style = MaterialTheme.typography.titleSmall, color = scheme.onSurfaceVariant)
        DyeColorChip(color = recipe.b)
        Text("→", style = MaterialTheme.typography.titleSmall, color = scheme.onSurfaceVariant)
        DyeColorChip(color = recipe.result, emphasized = true)
    }
}

@Composable
private fun DyeFlowerListCard(
    color: DyeColor,
    details: Map<String, FlowerDetailEntry>,
    originalMode: Boolean,
    onFlowerClick: (DyeFlower) -> Unit,
) {
    val flowers = remember(color, originalMode, details) {
        FlowerDyeCatalog.getFlowersByDyeColor(
            color = color,
            order = if (originalMode) DyeFlowerOrder.SINGLE_FIRST else DyeFlowerOrder.COST,
            details = details,
        )
    }
    var expanded by remember(color, originalMode) { mutableStateOf(false) }
    val previewCount = if (originalMode) 4 else 3
    val visible = if (expanded) flowers else flowers.take(previewCount)
    val scheme = MaterialTheme.colorScheme

    Surface(
        modifier = Modifier.fillMaxWidth(),
        shape = RoundedCornerShape(10.dp),
        color = if (originalMode) scheme.surfaceContainerLow else scheme.surface,
        border = BorderStroke(1.dp, scheme.outlineVariant.copy(alpha = 0.75f)),
    ) {
        Column(
            modifier = Modifier.fillMaxWidth().padding(10.dp),
            verticalArrangement = Arrangement.spacedBy(6.dp),
        ) {
            Row(
                modifier = Modifier.fillMaxWidth(),
                horizontalArrangement = Arrangement.SpaceBetween,
                verticalAlignment = Alignment.CenterVertically,
            ) {
                Row(
                    verticalAlignment = Alignment.CenterVertically,
                    horizontalArrangement = Arrangement.spacedBy(6.dp),
                ) {
                    if (originalMode) {
                        Text(
                            text = stringResource(R.string.flower_dye_original_title),
                            style = MaterialTheme.typography.titleSmall,
                            fontWeight = FontWeight.SemiBold,
                        )
                    }
                    DyeColorChip(color = color)
                    if (!originalMode) {
                        Text(
                            text = stringResource(R.string.flower_dye_pick_one),
                            style = MaterialTheme.typography.labelSmall,
                            color = scheme.onSurfaceVariant,
                        )
                    }
                }
                if (flowers.size > previewCount) {
                    TextButton(
                        onClick = { expanded = !expanded },
                        contentPadding = PaddingValues(horizontal = 8.dp, vertical = 2.dp),
                    ) {
                        Text(
                            text = if (expanded) {
                                stringResource(R.string.flower_dye_collapse)
                            } else {
                                stringResource(R.string.flower_dye_show_all_fmt, flowers.size)
                            },
                            style = MaterialTheme.typography.labelMedium,
                        )
                    }
                }
            }
            if (originalMode) {
                Text(
                    text = stringResource(R.string.flower_dye_original_hint),
                    style = MaterialTheme.typography.labelSmall,
                    color = scheme.onSurfaceVariant,
                )
            }
            visible.forEachIndexed { idx, flower ->
                if (idx > 0) HorizontalDivider(color = scheme.outlineVariant.copy(alpha = 0.4f))
                DyeFlowerRowItem(
                    flower = flower,
                    details = details,
                    onClick = { onFlowerClick(flower) },
                )
            }
        }
    }
}

@Composable
private fun DyeByFlowerSection(
    slotFirst: DyeFlower?,
    slotSecond: DyeFlower?,
    activePickerSlot: Int,
    details: Map<String, FlowerDetailEntry>,
    onTogglePicker: (Int) -> Unit,
    onClearSlot: (Int) -> Unit,
    onSwapSlots: () -> Unit,
    onPickFlower: (Int, DyeFlower) -> Unit,
    onFlowerDetailClick: (DyeFlower) -> Unit,
) {
    val scheme = MaterialTheme.colorScheme
    var searchQuery by remember(activePickerSlot) { mutableStateOf("") }
    val searchMatches = remember(searchQuery, details) {
        FlowerDyeCatalog.searchDyeFlowers(searchQuery, details)
    }

    SectionCard(title = stringResource(R.string.flower_dye_mode_by_flower)) {
        Column(verticalArrangement = Arrangement.spacedBy(8.dp)) {
            DyeFlowerSlotBox(
                slotNumber = 1,
                flower = slotFirst,
                expanded = activePickerSlot == 0,
                details = details,
                onTogglePicker = { onTogglePicker(0) },
                onClear = { onClearSlot(0) },
                onOpenDetail = onFlowerDetailClick,
            )

            Row(
                modifier = Modifier.fillMaxWidth(),
                horizontalArrangement = Arrangement.Center,
            ) {
                TextButton(
                    onClick = onSwapSlots,
                    enabled = slotFirst != null || slotSecond != null,
                ) {
                    Icon(Icons.Outlined.SwapHoriz, contentDescription = null, modifier = Modifier.size(18.dp))
                    Spacer(Modifier.width(4.dp))
                    Text(stringResource(R.string.flower_dye_swap_slots))
                }
            }

            DyeFlowerSlotBox(
                slotNumber = 2,
                flower = slotSecond,
                expanded = activePickerSlot == 1,
                details = details,
                onTogglePicker = { onTogglePicker(1) },
                onClear = { onClearSlot(1) },
                onOpenDetail = onFlowerDetailClick,
            )

            if (activePickerSlot == 0 || activePickerSlot == 1) {
                HorizontalDivider(color = scheme.outlineVariant.copy(alpha = 0.6f))
                OutlinedTextField(
                    value = searchQuery,
                    onValueChange = { searchQuery = it },
                    placeholder = { Text(stringResource(R.string.flower_dye_search_hint)) },
                    leadingIcon = { Icon(Icons.Outlined.Search, contentDescription = null, modifier = Modifier.size(18.dp)) },
                    trailingIcon = if (searchQuery.isNotEmpty()) {
                        {
                            IconButton(onClick = { searchQuery = "" }) {
                                Icon(Icons.Outlined.Close, contentDescription = null, modifier = Modifier.size(18.dp))
                            }
                        }
                    } else {
                        null
                    },
                    singleLine = true,
                    shape = RoundedCornerShape(10.dp),
                    modifier = Modifier.fillMaxWidth(),
                )
                if (searchMatches.isEmpty()) {
                    Text(
                        text = stringResource(R.string.flower_dye_no_flowers),
                        style = MaterialTheme.typography.bodySmall,
                        color = scheme.onSurfaceVariant,
                    )
                } else {
                    Column(
                        modifier = Modifier
                            .fillMaxWidth()
                            .heightIn(max = 260.dp),
                        verticalArrangement = Arrangement.spacedBy(2.dp),
                    ) {
                        searchMatches.take(24).forEachIndexed { idx, flower ->
                            if (idx > 0) HorizontalDivider(color = scheme.outlineVariant.copy(alpha = 0.35f))
                            DyeFlowerRowItem(
                                flower = flower,
                                details = details,
                                onClick = { onPickFlower(activePickerSlot, flower) },
                            )
                        }
                    }
                }
            }
        }
    }
}

@Composable
private fun DyeFlowerSlotBox(
    slotNumber: Int,
    flower: DyeFlower?,
    expanded: Boolean,
    details: Map<String, FlowerDetailEntry>,
    onTogglePicker: () -> Unit,
    onClear: () -> Unit,
    onOpenDetail: (DyeFlower) -> Unit,
) {
    val scheme = MaterialTheme.colorScheme
    Surface(
        modifier = Modifier.fillMaxWidth(),
        shape = RoundedCornerShape(10.dp),
        color = scheme.surface,
        border = BorderStroke(1.dp, if (expanded) scheme.primary else scheme.outlineVariant),
    ) {
        Column(modifier = Modifier.fillMaxWidth().padding(10.dp), verticalArrangement = Arrangement.spacedBy(6.dp)) {
            Row(
                modifier = Modifier.fillMaxWidth(),
                horizontalArrangement = Arrangement.SpaceBetween,
                verticalAlignment = Alignment.CenterVertically,
            ) {
                FilterChip(
                    selected = expanded,
                    onClick = onTogglePicker,
                    label = { Text(stringResource(R.string.flower_dye_slot_fmt, slotNumber)) },
                )
                if (flower != null) {
                    TextButton(onClick = onClear) {
                        Text(stringResource(R.string.flower_dye_clear_slot))
                    }
                }
            }
            if (flower != null) {
                DyeFlowerRowItem(
                    flower = flower,
                    details = details,
                    onClick = { onOpenDetail(flower) },
                )
            }
        }
    }
}

@Composable
private fun DyeFlowerRowItem(
    flower: DyeFlower,
    details: Map<String, FlowerDetailEntry>,
    onClick: () -> Unit,
) {
    val scheme = MaterialTheme.colorScheme
    val displayName = remember(flower) { FlowerCatalog.getFlowerIconName(flower.family, flower.color) }
    Row(
        modifier = Modifier
            .fillMaxWidth()
            .clip(RoundedCornerShape(8.dp))
            .clickable(onClick = onClick)
            .padding(horizontal = 6.dp, vertical = 6.dp),
        verticalAlignment = Alignment.CenterVertically,
        horizontalArrangement = Arrangement.spacedBy(10.dp),
    ) {
        FlowerVariantBadgeIcon(
            familyId = flower.family,
            colorId = flower.color,
            size = 34.dp,
            quality = flower.quality,
            details = details,
            contentDescription = displayName,
        )
        Column(modifier = Modifier.weight(1f), verticalArrangement = Arrangement.spacedBy(2.dp)) {
            Text(
                text = displayName,
                style = MaterialTheme.typography.bodyMedium,
                fontWeight = FontWeight.Medium,
                maxLines = 1,
                overflow = TextOverflow.Ellipsis,
            )
            Row(
                verticalAlignment = Alignment.CenterVertically,
                horizontalArrangement = Arrangement.spacedBy(6.dp),
            ) {
                flower.colors.forEach { c ->
                    DyeColorDot(color = c, size = 10.dp)
                }
                Text(
                    text = stringResource(R.string.flower_dye_price_fmt, flower.price),
                    style = MaterialTheme.typography.labelSmall.copy(fontFeatureSettings = "tnum"),
                    color = scheme.onSurfaceVariant,
                )
            }
        }
        Text(
            text = "×${flower.cost}",
            style = MaterialTheme.typography.titleSmall.copy(fontFeatureSettings = "tnum"),
            fontWeight = FontWeight.SemiBold,
            color = scheme.primary,
        )
    }
}

@Composable
internal fun DyeColorDot(
    color: DyeColor,
    size: Dp = 12.dp,
) {
    Box(
        modifier = Modifier
            .size(size)
            .clip(CircleShape)
            .background(Color(color.swatchHex))
            .border(0.75.dp, MaterialTheme.colorScheme.outline.copy(alpha = 0.6f), CircleShape),
    )
}

@Composable
internal fun DyeColorChip(
    color: DyeColor,
    modifier: Modifier = Modifier,
    emphasized: Boolean = false,
) {
    val scheme = MaterialTheme.colorScheme
    Row(
        modifier = modifier,
        verticalAlignment = Alignment.CenterVertically,
        horizontalArrangement = Arrangement.spacedBy(5.dp),
    ) {
        DyeColorDot(color = color, size = if (emphasized) 13.dp else 11.dp)
        Text(
            text = stringResource(dyeColorLabelRes(color)),
            style = if (emphasized) MaterialTheme.typography.titleSmall else MaterialTheme.typography.labelMedium,
            fontWeight = if (emphasized) FontWeight.Bold else FontWeight.Medium,
            color = scheme.onSurface,
            maxLines = 1,
        )
    }
}

/** 图鉴卡片内嵌染发素材摘要（用色色点 + 每次用量 + 快捷跳转至染发速查）。 */
@Composable
internal fun FlowerHandbookDyeRow(
    flower: DyeFlower,
    onLookupClick: () -> Unit,
) {
    val scheme = MaterialTheme.colorScheme
    Row(
        modifier = Modifier.fillMaxWidth().padding(top = 4.dp),
        verticalAlignment = Alignment.CenterVertically,
        horizontalArrangement = Arrangement.spacedBy(6.dp),
    ) {
        flower.colors.forEach { c ->
            DyeColorDot(color = c, size = 10.dp)
        }
        Text(
            text = stringResource(R.string.flower_dye_cost_fmt, flower.cost),
            style = MaterialTheme.typography.labelSmall.copy(fontFeatureSettings = "tnum"),
            color = scheme.onSurfaceVariant,
        )
        Spacer(Modifier.weight(1f))
        Text(
            text = stringResource(R.string.flower_dye_lookup_action),
            style = MaterialTheme.typography.labelSmall,
            fontWeight = FontWeight.SemiBold,
            color = scheme.primary,
            modifier = Modifier
                .clip(RoundedCornerShape(6.dp))
                .clickable(onClick = onLookupClick)
                .padding(horizontal = 6.dp, vertical = 2.dp),
        )
    }
}
