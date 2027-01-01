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
import androidx.compose.foundation.layout.size
import androidx.compose.foundation.lazy.LazyColumn
import androidx.compose.foundation.lazy.items
import androidx.compose.foundation.rememberScrollState
import androidx.compose.foundation.shape.CircleShape
import androidx.compose.foundation.shape.RoundedCornerShape
import androidx.compose.material.icons.Icons
import androidx.compose.material.icons.outlined.Check
import androidx.compose.material.icons.outlined.Close
import androidx.compose.material.icons.outlined.Search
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
import androidx.compose.runtime.getValue
import androidx.compose.runtime.mutableStateOf
import androidx.compose.runtime.remember
import androidx.compose.runtime.setValue
import androidx.compose.ui.Alignment
import androidx.compose.ui.Modifier
import androidx.compose.ui.draw.clip
import androidx.compose.ui.graphics.Color
import androidx.compose.ui.res.stringResource
import androidx.compose.ui.text.font.FontWeight
import androidx.compose.ui.text.style.TextOverflow
import androidx.compose.ui.unit.dp
import com.aliothmoon.maafw.R
import com.aliothmoon.maafw.flower.FlowerBoardAndJournal
import com.aliothmoon.maafw.flower.FlowerCatalog
import com.aliothmoon.maafw.flower.FlowerColorId
import com.aliothmoon.maafw.flower.FlowerDetailEntry
import com.aliothmoon.maafw.flower.FlowerDyeCatalog
import com.aliothmoon.maafw.flower.FlowerFamilyId
import com.aliothmoon.maafw.flower.FlowerRecipe
import com.aliothmoon.maafw.ui.components.MaaOutlinedButton
import com.aliothmoon.maafw.ui.cooking.neighborNameRes

@OptIn(ExperimentalLayoutApi::class)
@Composable
internal fun HandbookTabContent(
    selectedFamily: FlowerFamilyId,
    onSelectFamily: (FlowerFamilyId) -> Unit,
    roadmapTargetColor: FlowerColorId?,
    onSelectRoadmapTarget: (FlowerColorId) -> Unit,
    handbookFilter: FlowerHandbookFilter,
    onHandbookFilterChange: (FlowerHandbookFilter) -> Unit,
    inventory: Map<String, Int>,
    collected: Set<String>,
    details: Map<String, FlowerDetailEntry>,
    onToggleCollected: (FlowerFamilyId, FlowerColorId) -> Unit,
    onImportScanJson: (String) -> Unit,
    onOpenRecipeInPlanner: (FlowerRecipe) -> Unit,
    onOpenDyeLookup: ((sourceId: String) -> Unit)? = null,
) {
    val shopKeys = remember(details) { FlowerCatalog.shopFlowerKeys(details) }
    val allTiers = remember(selectedFamily) { FlowerCatalog.getFamilyColorTiers(selectedFamily) }
    val hybridColors = remember(allTiers) { allTiers.filter { it.second > 0 }.map { it.first } }
    val effectiveTarget = remember(roadmapTargetColor, hybridColors, selectedFamily) {
        roadmapTargetColor?.takeIf { c -> allTiers.any { it.first == c } }
            ?: hybridColors.lastOrNull()
            ?: defaultRoadmapTargetColor(selectedFamily)
    }
    val roadmap = remember(selectedFamily, effectiveTarget, inventory, collected, shopKeys) {
        effectiveTarget?.let { target ->
            buildBreedingRoadmap(
                family = selectedFamily,
                targetColor = target,
                inventory = inventory,
                collected = collected,
                shopFlowerKeys = shopKeys,
            )
        }
    }
    val filteredTiers = remember(selectedFamily, inventory, collected, details, handbookFilter) {
        filterHandbookVariants(selectedFamily, inventory, collected, details, handbookFilter)
            .groupBy { it.second }
            .toSortedMap()
    }
    val stages = remember(selectedFamily, inventory) {
        FlowerBoardAndJournal.unlockStages(FlowerCatalog.getFamilyRecipes(selectedFamily), inventory)
    }
    val neighborIds = remember(selectedFamily, details) {
        allTiers.flatMap { (color, _) ->
            val d = FlowerCatalog.lookupDetail(details, selectedFamily, color)
            d?.giftLoveNeighborIds.orEmpty() + d?.giftLikeNeighborIds.orEmpty()
        }.distinct().sorted()
    }
    var showImportDialog by remember { mutableStateOf(false) }

    LazyColumn(
        modifier = Modifier.fillMaxSize(),
        contentPadding = PaddingValues(16.dp),
        verticalArrangement = Arrangement.spacedBy(12.dp),
    ) {
        item {
            SectionCard(title = stringResource(R.string.flower_workbench_select_family)) {
                FlowerFamilySelectorChips(
                    selectedFamily = selectedFamily,
                    onSelectFamily = onSelectFamily,
                    details = details,
                    collected = collected,
                )
                Spacer(Modifier.height(8.dp))
                MaaOutlinedButton(
                    onClick = { showImportDialog = true },
                    modifier = Modifier.fillMaxWidth(),
                ) {
                    Text(stringResource(R.string.flower_workbench_scan_import_action))
                }
            }
        }

        // Wave 4C：杂交路线图可视化与规划卡片
        if (roadmap != null && hybridColors.isNotEmpty()) {
            item {
                val listSep = stringResource(R.string.flower_workbench_list_sep)
                val targetName = FlowerCatalog.getFlowerZhColorName(selectedFamily, roadmap.targetColor)
                SectionCard(
                    title = stringResource(
                        R.string.flower_workbench_roadmap_title_fmt,
                        targetName,
                        roadmap.steps.size,
                        roadmap.readyStepCount,
                    ),
                    leading = {
                        FlowerVariantBadgeIcon(
                            familyId = selectedFamily,
                            colorId = roadmap.targetColor,
                            size = 24.dp,
                            details = details,
                        )
                    },
                ) {
                    Text(
                        text = stringResource(R.string.flower_workbench_roadmap_target_label),
                        style = MaterialTheme.typography.labelSmall,
                        color = MaterialTheme.colorScheme.onSurfaceVariant,
                    )
                    Spacer(Modifier.height(4.dp))
                    FlowRow(
                        horizontalArrangement = Arrangement.spacedBy(6.dp),
                        verticalArrangement = Arrangement.spacedBy(4.dp),
                    ) {
                        hybridColors.forEach { color ->
                            FilterChip(
                                selected = color == roadmap.targetColor,
                                onClick = { onSelectRoadmapTarget(color) },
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
                    if (roadmap.baseColors.isNotEmpty()) {
                        Spacer(Modifier.height(6.dp))
                        Text(
                            text = stringResource(
                                R.string.flower_workbench_roadmap_base_fmt,
                                roadmap.baseColors.joinToString(listSep) { c ->
                                    FlowerCatalog.getFlowerZhColorName(selectedFamily, c)
                                },
                            ),
                            style = MaterialTheme.typography.bodySmall,
                            color = MaterialTheme.colorScheme.onSurfaceVariant,
                        )
                    }
                    Spacer(Modifier.height(8.dp))
                    Column(verticalArrangement = Arrangement.spacedBy(8.dp)) {
                        roadmap.steps.forEach { step ->
                            RoadmapStepRow(
                                step = step,
                                details = details,
                                onOpenPlanner = { onOpenRecipeInPlanner(step.recipe) },
                            )
                        }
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

        // Wave 4C / #1640：图鉴多维筛选面板（搜索 / 进度 / 商店 / 友邻喜好）
        item {
            Column(verticalArrangement = Arrangement.spacedBy(6.dp)) {
                OutlinedTextField(
                    value = handbookFilter.query,
                    onValueChange = { onHandbookFilterChange(handbookFilter.copy(query = it)) },
                    placeholder = { Text(stringResource(R.string.flower_workbench_handbook_search_hint)) },
                    leadingIcon = { Icon(Icons.Outlined.Search, null, Modifier.size(18.dp)) },
                    trailingIcon = if (handbookFilter.query.isNotEmpty()) {
                        {
                            IconButton(onClick = { onHandbookFilterChange(handbookFilter.copy(query = "")) }) {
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
                Row(
                    modifier = Modifier.fillMaxWidth().horizontalScroll(rememberScrollState()),
                    horizontalArrangement = Arrangement.spacedBy(6.dp),
                    verticalAlignment = Alignment.CenterVertically,
                ) {
                    listOf(
                        FlowerProgressFilter.ALL to R.string.flower_workbench_handbook_filter_all,
                        FlowerProgressFilter.COLLECTED to R.string.flower_workbench_handbook_filter_collected,
                        FlowerProgressFilter.UNCOLLECTED to R.string.flower_workbench_handbook_filter_uncollected,
                        FlowerProgressFilter.IN_STOCK to R.string.flower_workbench_handbook_filter_in_stock,
                    ).forEach { (prog, labelRes) ->
                        FilterChip(
                            selected = handbookFilter.progress == prog,
                            onClick = { onHandbookFilterChange(handbookFilter.copy(progress = prog)) },
                            label = { Text(stringResource(labelRes)) },
                        )
                    }
                    FilterChip(
                        selected = handbookFilter.shopOnly,
                        onClick = { onHandbookFilterChange(handbookFilter.copy(shopOnly = !handbookFilter.shopOnly)) },
                        label = { Text(stringResource(R.string.flower_workbench_handbook_filter_shop)) },
                    )
                    if (handbookFilter.hasActiveFilters) {
                        TextButton(onClick = { onHandbookFilterChange(FlowerHandbookFilter()) }) {
                            Text(stringResource(R.string.flower_workbench_handbook_filter_reset))
                        }
                    }
                }
                if (neighborIds.isNotEmpty()) {
                    Row(
                        modifier = Modifier.fillMaxWidth().horizontalScroll(rememberScrollState()),
                        horizontalArrangement = Arrangement.spacedBy(6.dp),
                    ) {
                        neighborIds.forEach { nid ->
                            val labelRes = neighborNameRes(nid)
                            val label = if (labelRes != null) stringResource(labelRes) else nid
                            FilterChip(
                                selected = handbookFilter.neighborId == nid,
                                onClick = {
                                    onHandbookFilterChange(
                                        handbookFilter.copy(neighborId = if (handbookFilter.neighborId == nid) null else nid),
                                    )
                                },
                                label = { Text(label) },
                            )
                        }
                    }
                }
            }
        }

        if (filteredTiers.isEmpty()) {
            item {
                Text(
                    text = stringResource(R.string.flower_workbench_handbook_empty),
                    style = MaterialTheme.typography.bodyMedium,
                    color = MaterialTheme.colorScheme.onSurfaceVariant,
                    modifier = Modifier.padding(vertical = 12.dp),
                )
            }
        } else {
            items(filteredTiers.entries.toList(), key = { it.key }) { (gen, pairs) ->
                SectionCard(
                    title = if (gen == 0) {
                        stringResource(R.string.flower_workbench_base_handbook)
                    } else {
                        stringResource(R.string.flower_workbench_gen_handbook_fmt, gen)
                    },
                ) {
                    Column(verticalArrangement = Arrangement.spacedBy(8.dp)) {
                        pairs.forEach { (colorId, _) ->
                            val key = FlowerCatalog.flowerKey(selectedFamily, colorId)
                            val isCollected = key in collected
                            val qty = inventory[key] ?: 0
                            val isShop = key in shopKeys
                            val detail = FlowerCatalog.lookupDetail(details, selectedFamily, colorId)
                            HandbookVariantCard(
                                familyId = selectedFamily,
                                colorId = colorId,
                                detail = detail,
                                details = details,
                                collected = isCollected,
                                stockCount = qty,
                                isShopFlower = isShop,
                                onToggleCollected = { onToggleCollected(selectedFamily, colorId) },
                                onOpenDyeLookup = onOpenDyeLookup,
                            )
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
private fun RoadmapStepRow(
    step: FlowerRoadmapStep,
    details: Map<String, FlowerDetailEntry>,
    onOpenPlanner: () -> Unit,
) {
    val scheme = MaterialTheme.colorScheme
    val r = step.recipe
    val border = if (step.isFinalTarget) scheme.primary else scheme.outlineVariant
    Surface(
        modifier = Modifier.fillMaxWidth(),
        shape = RoundedCornerShape(10.dp),
        color = if (step.isFinalTarget) scheme.primaryContainer.copy(alpha = 0.35f) else scheme.surface,
        border = BorderStroke(if (step.isFinalTarget) 1.5.dp else 1.dp, border),
    ) {
        Column(
            modifier = Modifier.fillMaxWidth().padding(10.dp),
            verticalArrangement = Arrangement.spacedBy(6.dp),
        ) {
            Row(
                modifier = Modifier.fillMaxWidth(),
                verticalAlignment = Alignment.CenterVertically,
                horizontalArrangement = Arrangement.SpaceBetween,
            ) {
                Row(
                    verticalAlignment = Alignment.CenterVertically,
                    horizontalArrangement = Arrangement.spacedBy(5.dp),
                    modifier = Modifier.weight(1f),
                ) {
                    Text(
                        text = stringResource(R.string.flower_workbench_recipe_gen_fmt, step.generation),
                        style = MaterialTheme.typography.labelSmall,
                        color = scheme.primary,
                        fontWeight = FontWeight.SemiBold,
                    )
                    FlowerVariantBadgeIcon(r.family, r.parentA, 22.dp, details = details)
                    Text(
                        text = FlowerCatalog.getFlowerZhColorName(r.family, r.parentA),
                        style = MaterialTheme.typography.bodySmall,
                        maxLines = 1,
                    )
                    Text("×", style = MaterialTheme.typography.bodySmall, color = scheme.onSurfaceVariant)
                    FlowerVariantBadgeIcon(r.family, r.parentB, 22.dp, details = details)
                    Text(
                        text = FlowerCatalog.getFlowerZhColorName(r.family, r.parentB),
                        style = MaterialTheme.typography.bodySmall,
                        maxLines = 1,
                    )
                    Text("→", style = MaterialTheme.typography.bodySmall, color = scheme.onSurfaceVariant)
                    FlowerVariantBadgeIcon(r.family, r.result, 24.dp, details = details)
                    Text(
                        text = FlowerCatalog.getFlowerZhColorName(r.family, r.result),
                        style = MaterialTheme.typography.titleSmall,
                        fontWeight = FontWeight.SemiBold,
                        maxLines = 1,
                        overflow = TextOverflow.Ellipsis,
                    )
                }
                TextButton(onClick = onOpenPlanner) {
                    Text(stringResource(R.string.flower_workbench_roadmap_open_planner))
                }
            }
            HorizontalDivider(color = scheme.outlineVariant.copy(alpha = 0.45f))
            Row(
                modifier = Modifier.fillMaxWidth(),
                horizontalArrangement = Arrangement.spacedBy(8.dp),
                verticalAlignment = Alignment.CenterVertically,
            ) {
                Text(
                    text = if (step.readyToBreed) {
                        stringResource(R.string.flower_workbench_roadmap_ready_badge)
                    } else {
                        stringResource(R.string.flower_workbench_roadmap_missing_badge)
                    },
                    style = MaterialTheme.typography.labelSmall,
                    fontWeight = FontWeight.SemiBold,
                    color = if (step.readyToBreed) scheme.primary else scheme.error,
                )
                if (step.parentAIsShop || step.parentBIsShop) {
                    Text(
                        text = stringResource(R.string.flower_workbench_roadmap_shop_badge),
                        style = MaterialTheme.typography.labelSmall,
                        color = scheme.secondary,
                    )
                }
                if (step.resultCollected) {
                    Text(
                        text = stringResource(R.string.flower_workbench_roadmap_collected_badge),
                        style = MaterialTheme.typography.labelSmall,
                        color = scheme.tertiary,
                    )
                }
            }
        }
    }
}

/** 单个花卉图鉴变体卡片：展示 `40.dp` 品质描边花朵徽章、名称、库存/商店标签与详情，点击即可切换收集状态。 */
@Composable
private fun HandbookVariantCard(
    familyId: FlowerFamilyId,
    colorId: FlowerColorId,
    detail: FlowerDetailEntry?,
    details: Map<String, FlowerDetailEntry>,
    collected: Boolean,
    stockCount: Int,
    isShopFlower: Boolean,
    onToggleCollected: () -> Unit,
    onOpenDyeLookup: ((sourceId: String) -> Unit)? = null,
) {
    val dyeFlower = remember(familyId, colorId, details) {
        FlowerDyeCatalog.getDyeFlower(familyId, colorId, details)
    }
    val qualityTier = remember(familyId, colorId, detail, details) {
        resolveFlowerQualityTier(
            familyId = familyId,
            colorId = colorId,
            details = details,
            qualityHint = detail?.quality,
        )
    }
    val cardBorderColor = if (collected) {
        flowerQualityBorderColor(tier = qualityTier, locked = false).copy(alpha = 0.55f)
    } else {
        MaterialTheme.colorScheme.outlineVariant.copy(alpha = 0.55f)
    }
    val containerColor = if (collected) {
        MaterialTheme.colorScheme.surface
    } else {
        MaterialTheme.colorScheme.surfaceContainer.copy(alpha = 0.72f)
    }
    val cardShape = RoundedCornerShape(12.dp)

    Surface(
        modifier = Modifier
            .fillMaxWidth()
            .clip(cardShape)
            .clickable(onClick = onToggleCollected),
        shape = cardShape,
        color = containerColor,
        border = BorderStroke(1.dp, cardBorderColor),
    ) {
        Row(
            modifier = Modifier
                .fillMaxWidth()
                .padding(horizontal = 10.dp, vertical = 9.dp),
            verticalAlignment = Alignment.CenterVertically,
            horizontalArrangement = Arrangement.spacedBy(12.dp),
        ) {
            FlowerVariantBadgeIcon(
                familyId = familyId,
                colorId = colorId,
                size = 40.dp,
                locked = !collected,
                quality = detail?.quality,
                details = details,
                contentDescription = detail?.name ?: FlowerCatalog.getFlowerIconName(familyId, colorId),
            )
            Column(modifier = Modifier.weight(1f)) {
                Row(
                    verticalAlignment = Alignment.CenterVertically,
                    horizontalArrangement = Arrangement.spacedBy(6.dp),
                ) {
                    Text(
                        text = detail?.name ?: FlowerCatalog.getFlowerIconName(familyId, colorId),
                        style = MaterialTheme.typography.titleSmall,
                        fontWeight = if (collected) FontWeight.SemiBold else FontWeight.Medium,
                        color = if (collected) {
                            MaterialTheme.colorScheme.onSurface
                        } else {
                            MaterialTheme.colorScheme.onSurface.copy(alpha = 0.72f)
                        },
                    )
                    if (stockCount > 0) {
                        Text(
                            text = stringResource(R.string.flower_workbench_handbook_stock_badge_fmt, stockCount),
                            style = MaterialTheme.typography.labelSmall,
                            color = MaterialTheme.colorScheme.primary,
                        )
                    }
                    if (isShopFlower) {
                        Text(
                            text = stringResource(R.string.flower_dye_shop_unlimited_badge),
                            style = MaterialTheme.typography.labelSmall,
                            fontWeight = FontWeight.SemiBold,
                            color = MaterialTheme.colorScheme.secondary,
                        )
                    }
                }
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
                if (dyeFlower != null && onOpenDyeLookup != null) {
                    FlowerHandbookDyeRow(
                        flower = dyeFlower,
                        onLookupClick = { onOpenDyeLookup(dyeFlower.sourceId) },
                    )
                }
            }
            Box(
                modifier = Modifier
                    .size(28.dp)
                    .clip(CircleShape)
                    .background(
                        if (collected) {
                            MaterialTheme.colorScheme.primaryContainer
                        } else {
                            Color.Transparent
                        },
                    )
                    .border(
                        width = 1.dp,
                        color = if (collected) {
                            MaterialTheme.colorScheme.primary
                        } else {
                            MaterialTheme.colorScheme.outlineVariant
                        },
                        shape = CircleShape,
                    ),
                contentAlignment = Alignment.Center,
            ) {
                Icon(
                    imageVector = Icons.Outlined.Check,
                    contentDescription = null,
                    modifier = Modifier.size(16.dp),
                    tint = if (collected) {
                        MaterialTheme.colorScheme.primary
                    } else {
                        MaterialTheme.colorScheme.outlineVariant
                    },
                )
            }
        }
    }
}
