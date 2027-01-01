package com.aliothmoon.maafw.ui.cooking

import androidx.compose.foundation.BorderStroke
import androidx.compose.foundation.background
import androidx.compose.foundation.border
import androidx.compose.foundation.clickable
import androidx.compose.foundation.layout.Arrangement
import androidx.compose.foundation.layout.Box
import androidx.compose.foundation.layout.Column
import androidx.compose.foundation.layout.ExperimentalLayoutApi
import androidx.compose.foundation.layout.FlowRow
import androidx.compose.foundation.layout.PaddingValues
import androidx.compose.foundation.layout.Row
import androidx.compose.foundation.layout.Spacer
import androidx.compose.foundation.layout.fillMaxWidth
import androidx.compose.foundation.layout.heightIn
import androidx.compose.foundation.layout.padding
import androidx.compose.foundation.layout.size
import androidx.compose.foundation.layout.widthIn
import androidx.compose.foundation.lazy.LazyColumn
import androidx.compose.foundation.lazy.itemsIndexed
import androidx.compose.foundation.rememberScrollState
import androidx.compose.foundation.shape.CircleShape
import androidx.compose.foundation.shape.RoundedCornerShape
import androidx.compose.foundation.verticalScroll
import androidx.compose.material.icons.Icons
import androidx.compose.material.icons.automirrored.rounded.ArrowBack
import androidx.compose.material.icons.automirrored.rounded.KeyboardArrowRight
import androidx.compose.material.icons.outlined.AutoAwesome
import androidx.compose.material.icons.outlined.Bolt
import androidx.compose.material.icons.outlined.Calculate
import androidx.compose.material.icons.outlined.CardGiftcard
import androidx.compose.material.icons.outlined.Check
import androidx.compose.material.icons.outlined.Close
import androidx.compose.material.icons.outlined.LockOpen
import androidx.compose.material.icons.outlined.RestaurantMenu
import androidx.compose.material.icons.outlined.Search
import androidx.compose.material.icons.outlined.SwapHoriz
import androidx.compose.material.icons.rounded.Add
import androidx.compose.material.icons.rounded.ExpandLess
import androidx.compose.material.icons.rounded.ExpandMore
import androidx.compose.material3.Card
import androidx.compose.material3.CardDefaults
import androidx.compose.material3.FilledTonalButton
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
import androidx.compose.runtime.mutableStateOf
import androidx.compose.runtime.remember
import androidx.compose.runtime.setValue
import androidx.compose.ui.Alignment
import androidx.compose.ui.Modifier
import androidx.compose.ui.draw.clip
import androidx.compose.ui.graphics.Color
import androidx.compose.ui.graphics.luminance
import androidx.compose.ui.platform.LocalConfiguration
import androidx.compose.ui.res.stringResource
import androidx.compose.ui.text.font.FontWeight
import androidx.compose.ui.text.style.TextOverflow
import androidx.compose.ui.unit.dp
import androidx.compose.ui.window.Dialog
import androidx.compose.ui.window.DialogProperties
import com.aliothmoon.maafw.R
import com.aliothmoon.maafw.cooking.CookingGiftReaction
import com.aliothmoon.maafw.cooking.CookingItemSpec
import com.aliothmoon.maafw.cooking.CookingQuality
import com.aliothmoon.maafw.cooking.CookingRecipe
import com.aliothmoon.maafw.ui.components.MaaOutlinedButton
import com.aliothmoon.maafw.ui.handbook.HandbookItemIcon
import java.util.Locale

private const val MAX_PREVIEW_CANDIDATES = 6

/** 菜谱详情与互动完美售价试算弹窗（对齐上游 `CookingWorkbenchModal` + `CookingSale` + #1678 奇迹盛宴互跳）。 */
@Composable
internal fun RecipeDetailDialog(
    entry: RecipeCatalogEntry,
    onDismiss: () -> Unit,
    allEntries: List<RecipeCatalogEntry> = emptyList(),
    previousEntry: RecipeCatalogEntry? = null,
    collected: Boolean = false,
    onToggleCollected: (() -> Unit)? = null,
    onNavigateBack: (() -> Unit)? = null,
    onNavigateToRecipe: ((String) -> Unit)? = null,
    onAddToCookingPlan: ((CookingRecipe, Int) -> Unit)? = null,
) {
    val configuration = LocalConfiguration.current
    val languageTag = remember(configuration) {
        configuration.locales[0]?.toLanguageTag().orEmpty().ifBlank { "zh-CN" }
    }
    val maxDialogHeight = (configuration.screenHeightDp * 0.88f).coerceAtLeast(360f).dp
    var saleSelections by remember(entry.recipe.id) { mutableStateOf(buildInitialSaleSelections(entry)) }
    var pickingSlotIndex by remember(entry.recipe.id) { mutableStateOf<Int?>(null) }
    var expandMiracleSources by remember(entry.recipe.id) { mutableStateOf(false) }
    val saleEstimate = remember(saleSelections) { computeSaleEstimate(saleSelections) }
    val miracleSources = remember(entry.recipe.id, allEntries) {
        miracleFeastSourceRecipes(entry, allEntries)
    }
    val miracleTarget = remember(entry.recipe.id, allEntries) {
        miracleFeastForRecipe(entry, allEntries)
    }

    Dialog(onDismissRequest = onDismiss, properties = DialogProperties(usePlatformDefaultWidth = false)) {
        Surface(
            modifier = Modifier.fillMaxWidth(0.94f).widthIn(max = 560.dp).heightIn(max = maxDialogHeight),
            shape = RoundedCornerShape(20.dp),
            color = MaterialTheme.colorScheme.surface,
            tonalElevation = 6.dp,
            border = BorderStroke(1.dp, MaterialTheme.colorScheme.outlineVariant),
        ) {
            Column(modifier = Modifier.fillMaxWidth()) {
                if (previousEntry != null && onNavigateBack != null) {
                    Row(
                        modifier = Modifier
                            .fillMaxWidth()
                            .padding(start = 12.dp, end = 12.dp, top = 10.dp),
                        verticalAlignment = Alignment.CenterVertically,
                    ) {
                        Surface(
                            shape = RoundedCornerShape(999.dp),
                            color = MaterialTheme.colorScheme.secondaryContainer.copy(alpha = 0.72f),
                            modifier = Modifier.clickable(onClick = onNavigateBack),
                        ) {
                            Row(
                                modifier = Modifier.padding(horizontal = 10.dp, vertical = 5.dp),
                                verticalAlignment = Alignment.CenterVertically,
                                horizontalArrangement = Arrangement.spacedBy(4.dp),
                            ) {
                                Icon(
                                    imageVector = Icons.AutoMirrored.Rounded.ArrowBack,
                                    contentDescription = null,
                                    tint = MaterialTheme.colorScheme.onSecondaryContainer,
                                    modifier = Modifier.size(14.dp),
                                )
                                Text(
                                    text = stringResource(
                                        R.string.recipe_workbench_detail_back_to,
                                        previousEntry.recipe.name,
                                    ),
                                    style = MaterialTheme.typography.labelMedium,
                                    color = MaterialTheme.colorScheme.onSecondaryContainer,
                                    maxLines = 1,
                                    overflow = TextOverflow.Ellipsis,
                                )
                            }
                        }
                    }
                }
                RecipeDetailHeader(
                    entry = entry,
                    collected = collected,
                    onToggleCollected = onToggleCollected,
                    onDismiss = onDismiss,
                )
                HorizontalDivider(color = MaterialTheme.colorScheme.outlineVariant)

                Column(
                    modifier = Modifier
                        .weight(1f, fill = false)
                        .fillMaxWidth()
                        .verticalScroll(rememberScrollState())
                        .padding(horizontal = 16.dp, vertical = 12.dp),
                    verticalArrangement = Arrangement.spacedBy(12.dp),
                ) {
                    RecipeOverviewSection(entry = entry, languageTag = languageTag)
                    if (miracleSources.isNotEmpty() && onNavigateToRecipe != null) {
                        RecipeMiracleSourcesSection(
                            styleTag = entry.recipe.tags.firstOrNull().orEmpty(),
                            sources = miracleSources,
                            expanded = expandMiracleSources,
                            onToggleExpand = { expandMiracleSources = !expandMiracleSources },
                            onSelectRecipe = onNavigateToRecipe,
                        )
                    }
                    if (miracleTarget != null && onNavigateToRecipe != null) {
                        RecipeMiracleTriggerSection(
                            miracleFeast = miracleTarget,
                            onSelectRecipe = { onNavigateToRecipe(miracleTarget.recipe.id) },
                        )
                    }
                    RecipeIngredientsSection(
                        entry = entry,
                        saleSelections = saleSelections,
                        languageTag = languageTag,
                        onSelectCandidate = { slotIdx, candIdx ->
                            saleSelections = updateSaleSelectionItem(saleSelections, slotIdx, candIdx)
                        },
                    )
                    RecipeSaleCalculatorSection(
                        selections = saleSelections,
                        estimate = saleEstimate,
                        languageTag = languageTag,
                        onOpenPicker = { pickingSlotIndex = it },
                        onSelectStar = { slotIdx, star ->
                            saleSelections = updateSaleSelectionStar(saleSelections, slotIdx, star)
                        },
                    )
                    val reactions = entry.detail?.giftReactions.orEmpty()
                    if (reactions.isNotEmpty()) {
                        RecipeGiftReactionsSection(reactions = reactions, languageTag = languageTag)
                    }
                }

                HorizontalDivider(color = MaterialTheme.colorScheme.outlineVariant)
                Row(
                    modifier = Modifier.fillMaxWidth().padding(horizontal = 16.dp, vertical = 10.dp),
                    horizontalArrangement = Arrangement.spacedBy(8.dp, Alignment.End),
                    verticalAlignment = Alignment.CenterVertically,
                ) {
                    if (onAddToCookingPlan != null) {
                        val defaultRounds = remember(entry.craftableDishes) {
                            computeDefaultAddRounds(entry.craftableDishes)
                        }
                        FilledTonalButton(
                            onClick = {
                                onAddToCookingPlan(entry.recipe, defaultRounds)
                                onDismiss()
                            },
                        ) {
                            Icon(
                                imageVector = Icons.Rounded.Add,
                                contentDescription = null,
                                modifier = Modifier.size(18.dp),
                            )
                            Spacer(Modifier.size(4.dp))
                            Text(stringResource(R.string.recipe_workbench_add_to_plan))
                        }
                    }
                    MaaOutlinedButton(onClick = onDismiss) {
                        Text(stringResource(R.string.recipe_workbench_detail_close))
                    }
                }
            }
        }
    }

    val activePickingSelection = remember(pickingSlotIndex, saleSelections) {
        pickingSlotIndex?.let { slotIdx ->
            saleSelections.firstOrNull { it.slotIndex == slotIdx }?.takeIf { it.candidates.size > 1 }
        }
    }
    LaunchedEffect(pickingSlotIndex, activePickingSelection) {
        if (pickingSlotIndex != null && activePickingSelection == null) {
            pickingSlotIndex = null
        }
    }
    activePickingSelection?.let { target ->
        SlotCandidatePickerDialog(
            selection = target,
            languageTag = languageTag,
            onSelect = { candIdx ->
                saleSelections = updateSaleSelectionItem(saleSelections, target.slotIndex, candIdx)
                pickingSlotIndex = null
            },
            onDismiss = { pickingSlotIndex = null },
        )
    }
}

@OptIn(ExperimentalLayoutApi::class)
@Composable
private fun RecipeDetailHeader(
    entry: RecipeCatalogEntry,
    collected: Boolean,
    onToggleCollected: (() -> Unit)?,
    onDismiss: () -> Unit,
) {
    val recipe = entry.recipe
    val detail = entry.detail
    val scheme = MaterialTheme.colorScheme
    val qualityAccent = recipeQualityAccentColor(recipe.quality)
    val subtitle = remember(recipe.name, detail?.enName, detail?.twName) {
        buildList {
            detail?.enName?.trim()?.takeIf { it.isNotEmpty() }?.let { add(it) }
            detail?.twName?.trim()?.takeIf { it.isNotEmpty() && it != recipe.name }?.let { add(it) }
        }.joinToString(" · ")
    }

    Row(
        modifier = Modifier.fillMaxWidth().padding(start = 16.dp, end = 8.dp, top = 14.dp, bottom = 12.dp),
        horizontalArrangement = Arrangement.spacedBy(12.dp),
        verticalAlignment = Alignment.Top,
    ) {
        Box(
            modifier = if (onToggleCollected != null) {
                Modifier
                    .clip(RoundedCornerShape(12.dp))
                    .clickable(
                        onClickLabel = stringResource(R.string.recipe_col_toggle_cd),
                        onClick = onToggleCollected,
                    )
            } else {
                Modifier
            },
        ) {
            RecipeFramedIcon(itemName = recipe.name, quality = recipe.quality, sizeDp = 56)
            if (onToggleCollected != null && collected) {
                Box(
                    modifier = Modifier
                        .align(Alignment.BottomEnd)
                        .size(20.dp)
                        .clip(CircleShape)
                        .background(scheme.primary)
                        .border(1.5.dp, scheme.surface, CircleShape),
                    contentAlignment = Alignment.Center,
                ) {
                    Icon(
                        imageVector = Icons.Outlined.Check,
                        contentDescription = stringResource(R.string.recipe_col_status_collected),
                        tint = scheme.onPrimary,
                        modifier = Modifier.size(12.dp),
                    )
                }
            }
        }
        Column(modifier = Modifier.weight(1f), verticalArrangement = Arrangement.spacedBy(5.dp)) {
            Text(recipe.name, style = MaterialTheme.typography.titleLarge, fontWeight = FontWeight.Bold, color = scheme.onSurface)
            if (subtitle.isNotEmpty()) {
                Text(subtitle, style = MaterialTheme.typography.bodySmall, color = scheme.onSurfaceVariant, maxLines = 2, overflow = TextOverflow.Ellipsis)
            }
            FlowRow(horizontalArrangement = Arrangement.spacedBy(6.dp), verticalArrangement = Arrangement.spacedBy(4.dp)) {
                if (onToggleCollected != null) {
                    Surface(
                        shape = RoundedCornerShape(6.dp),
                        color = if (collected) scheme.primaryContainer else scheme.surfaceContainerHigh,
                        modifier = Modifier
                            .clip(RoundedCornerShape(6.dp))
                            .clickable(onClick = onToggleCollected),
                    ) {
                        Row(
                            modifier = Modifier.padding(horizontal = 6.dp, vertical = 2.dp),
                            verticalAlignment = Alignment.CenterVertically,
                            horizontalArrangement = Arrangement.spacedBy(3.dp),
                        ) {
                            if (collected) {
                                Icon(Icons.Outlined.Check, null, tint = scheme.onPrimaryContainer, modifier = Modifier.size(12.dp))
                            }
                            Text(
                                text = stringResource(
                                    if (collected) R.string.recipe_col_status_collected else R.string.recipe_col_status_uncollected,
                                ),
                                style = MaterialTheme.typography.labelSmall,
                                fontWeight = FontWeight.SemiBold,
                                color = if (collected) scheme.onPrimaryContainer else scheme.onSurfaceVariant,
                            )
                        }
                    }
                }
                RecipeTinyPill(stringResource(qualityLabelRes(recipe.quality)), qualityAccent.copy(alpha = 0.16f), qualityAccent)
                RecipeTinyPill(stringResource(applianceLabelRes(recipe.appliance)), scheme.surfaceContainerHigh, scheme.onSurfaceVariant)
                RecipeTinyPill(stringResource(categoryLabelRes(recipe.category)), scheme.surfaceContainerHigh, scheme.onSurfaceVariant)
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
                Surface(shape = RoundedCornerShape(6.dp), color = scheme.primaryContainer) {
                    Row(
                        modifier = Modifier.padding(horizontal = 6.dp, vertical = 2.dp),
                        verticalAlignment = Alignment.CenterVertically,
                        horizontalArrangement = Arrangement.spacedBy(2.dp),
                    ) {
                        Icon(Icons.Outlined.Bolt, null, tint = scheme.onPrimaryContainer, modifier = Modifier.size(12.dp))
                        Text(
                            text = stringResource(R.string.recipe_workbench_stamina_fmt, recipe.stamina),
                            style = MaterialTheme.typography.labelSmall.copy(fontWeight = FontWeight.SemiBold, fontFeatureSettings = "tnum"),
                            color = scheme.onPrimaryContainer,
                        )
                    }
                }
                if (recipe.buffLabel.isNotBlank()) {
                    Surface(shape = RoundedCornerShape(6.dp), color = scheme.tertiaryContainer) {
                        Row(
                            modifier = Modifier.padding(horizontal = 6.dp, vertical = 2.dp),
                            verticalAlignment = Alignment.CenterVertically,
                            horizontalArrangement = Arrangement.spacedBy(3.dp),
                        ) {
                            Icon(Icons.Outlined.AutoAwesome, null, tint = scheme.onTertiaryContainer, modifier = Modifier.size(12.dp))
                            Text(recipe.buffLabel, style = MaterialTheme.typography.labelSmall, color = scheme.onTertiaryContainer)
                        }
                    }
                }
            }
        }
        IconButton(onClick = onDismiss) {
            Icon(Icons.Outlined.Close, contentDescription = stringResource(R.string.recipe_workbench_detail_close))
        }
    }
}

@Composable
private fun RecipeOverviewSection(entry: RecipeCatalogEntry, languageTag: String) {
    val detail = entry.detail
    val scheme = MaterialTheme.colorScheme
    val description = detail?.description?.resolve(languageTag).orEmpty()
    val unlockText = resolveUnlockSummary(entry)

    DetailSectionCard(title = stringResource(R.string.recipe_workbench_detail_desc_section)) {
        if (description.isNotBlank()) {
            Text(description, style = MaterialTheme.typography.bodyMedium, color = scheme.onSurface)
        }
        Row(modifier = Modifier.fillMaxWidth(), verticalAlignment = Alignment.CenterVertically, horizontalArrangement = Arrangement.spacedBy(6.dp)) {
            Icon(Icons.Outlined.LockOpen, null, tint = scheme.primary, modifier = Modifier.size(16.dp))
            Text("${stringResource(R.string.recipe_workbench_detail_unlock_label)}: $unlockText", style = MaterialTheme.typography.bodySmall, color = scheme.onSurfaceVariant)
        }
        if (detail != null) {
            Row(modifier = Modifier.fillMaxWidth(), horizontalArrangement = Arrangement.spacedBy(8.dp)) {
                MetricMiniCard(stringResource(R.string.recipe_workbench_detail_learn_xp_label), "+${detail.learnXp}", Modifier.weight(1f))
                MetricMiniCard(stringResource(R.string.recipe_workbench_detail_cook_xp_label), "+${detail.cookXp}", Modifier.weight(1f))
                MetricMiniCard(stringResource(R.string.recipe_workbench_detail_favor_label), "+${detail.favor}", Modifier.weight(1f))
            }
        }
        val notes = detail?.notes.orEmpty().filter { it.isNotBlank() }
        if (notes.isNotEmpty()) {
            Column(verticalArrangement = Arrangement.spacedBy(3.dp)) {
                Text(stringResource(R.string.recipe_workbench_detail_notes_label), style = MaterialTheme.typography.labelMedium, fontWeight = FontWeight.SemiBold, color = scheme.onSurfaceVariant)
                notes.forEach { note -> Text("• $note", style = MaterialTheme.typography.bodySmall, color = scheme.onSurfaceVariant) }
            }
        }
    }
}

@Composable
private fun RecipeMiracleSourcesSection(
    styleTag: String,
    sources: List<RecipeCatalogEntry>,
    expanded: Boolean,
    onToggleExpand: () -> Unit,
    onSelectRecipe: (String) -> Unit,
) {
    val scheme = MaterialTheme.colorScheme
    val visible = if (expanded) sources else sources.take(MIRACLE_FEAST_TOP_COUNT)
    DetailSectionCard(title = stringResource(R.string.recipe_workbench_miracle_sources_title)) {
        if (styleTag.isNotBlank()) {
            Text(
                text = stringResource(R.string.recipe_workbench_miracle_sources_hint, styleTag, sources.size),
                style = MaterialTheme.typography.bodySmall,
                color = scheme.onSurfaceVariant,
            )
        }
        Column(verticalArrangement = Arrangement.spacedBy(6.dp)) {
            visible.forEach { item ->
                val metaParts = buildList {
                    add(stringResource(categoryLabelRes(item.recipe.category)))
                    add(stringResource(applianceLabelRes(item.recipe.appliance)))
                    item.detail?.level?.let { add("Lv.$it") }
                }.joinToString(" · ")
                Surface(
                    shape = RoundedCornerShape(10.dp),
                    color = scheme.surfaceContainerLow,
                    border = BorderStroke(1.dp, scheme.outlineVariant),
                    modifier = Modifier
                        .fillMaxWidth()
                        .clickable { onSelectRecipe(item.recipe.id) },
                ) {
                    Row(
                        modifier = Modifier
                            .fillMaxWidth()
                            .padding(horizontal = 10.dp, vertical = 8.dp),
                        verticalAlignment = Alignment.CenterVertically,
                        horizontalArrangement = Arrangement.spacedBy(10.dp),
                    ) {
                        RecipeFramedIcon(itemName = item.recipe.name, quality = item.recipe.quality, sizeDp = 34)
                        Column(modifier = Modifier.weight(1f), verticalArrangement = Arrangement.spacedBy(2.dp)) {
                            Text(
                                text = item.recipe.name,
                                style = MaterialTheme.typography.bodyMedium,
                                fontWeight = FontWeight.SemiBold,
                                color = scheme.onSurface,
                                maxLines = 1,
                                overflow = TextOverflow.Ellipsis,
                            )
                            Text(
                                text = metaParts,
                                style = MaterialTheme.typography.labelSmall,
                                color = scheme.onSurfaceVariant,
                                maxLines = 1,
                                overflow = TextOverflow.Ellipsis,
                            )
                        }
                        Icon(
                            imageVector = Icons.AutoMirrored.Rounded.KeyboardArrowRight,
                            contentDescription = null,
                            tint = scheme.onSurfaceVariant,
                            modifier = Modifier.size(18.dp),
                        )
                    }
                }
            }
        }
        if (sources.size > MIRACLE_FEAST_TOP_COUNT) {
            TextButton(
                onClick = onToggleExpand,
                contentPadding = PaddingValues(horizontal = 8.dp, vertical = 4.dp),
            ) {
                Icon(
                    imageVector = if (expanded) Icons.Rounded.ExpandLess else Icons.Rounded.ExpandMore,
                    contentDescription = null,
                    modifier = Modifier.size(16.dp),
                )
                Spacer(Modifier.size(4.dp))
                Text(
                    text = if (expanded) {
                        stringResource(R.string.recipe_workbench_miracle_sources_collapse, MIRACLE_FEAST_TOP_COUNT)
                    } else {
                        stringResource(R.string.recipe_workbench_miracle_sources_expand, sources.size)
                    },
                    style = MaterialTheme.typography.labelMedium,
                )
            }
        }
    }
}

@Composable
private fun RecipeMiracleTriggerSection(
    miracleFeast: RecipeCatalogEntry,
    onSelectRecipe: () -> Unit,
) {
    val scheme = MaterialTheme.colorScheme
    DetailSectionCard(title = stringResource(R.string.recipe_workbench_miracle_trigger_title)) {
        Surface(
            shape = RoundedCornerShape(10.dp),
            color = scheme.tertiaryContainer.copy(alpha = 0.45f),
            border = BorderStroke(1.dp, scheme.outlineVariant),
            modifier = Modifier
                .fillMaxWidth()
                .clickable(onClick = onSelectRecipe),
        ) {
            Row(
                modifier = Modifier
                    .fillMaxWidth()
                    .padding(horizontal = 10.dp, vertical = 8.dp),
                verticalAlignment = Alignment.CenterVertically,
                horizontalArrangement = Arrangement.spacedBy(10.dp),
            ) {
                RecipeFramedIcon(
                    itemName = miracleFeast.recipe.name,
                    quality = miracleFeast.recipe.quality,
                    sizeDp = 34,
                )
                Text(
                    text = miracleFeast.recipe.name,
                    style = MaterialTheme.typography.bodyMedium,
                    fontWeight = FontWeight.SemiBold,
                    color = scheme.onSurface,
                    modifier = Modifier.weight(1f),
                    maxLines = 1,
                    overflow = TextOverflow.Ellipsis,
                )
                Icon(
                    imageVector = Icons.AutoMirrored.Rounded.KeyboardArrowRight,
                    contentDescription = null,
                    tint = scheme.onSurfaceVariant,
                    modifier = Modifier.size(18.dp),
                )
            }
        }
    }
}

@Composable
private fun resolveUnlockSummary(entry: RecipeCatalogEntry): String {
    val detail = entry.detail
    if (detail != null) {
        return when (detail.unlockKind.trim()) {
            "level" -> detail.level?.let { stringResource(R.string.recipe_workbench_detail_unlock_level_fmt, it) }
                ?: entry.recipe.unlockCondition.ifBlank { stringResource(R.string.recipe_workbench_detail_unlock_unknown) }
            "neighborOrQuest" -> {
                val src = detail.unlockSource?.trim().orEmpty()
                if (src.isNotEmpty()) stringResource(R.string.recipe_workbench_detail_unlock_neighbor_fmt, src)
                else stringResource(R.string.recipe_workbench_detail_unlock_neighbor_generic)
            }
            "freeCooking" -> stringResource(R.string.recipe_workbench_detail_unlock_free)
            else -> entry.recipe.unlockCondition.ifBlank { stringResource(R.string.recipe_workbench_detail_unlock_unknown) }
        }
    }
    return entry.recipe.unlockCondition.ifBlank { stringResource(R.string.recipe_workbench_detail_unlock_unknown) }
}

@OptIn(ExperimentalLayoutApi::class)
@Composable
private fun RecipeIngredientsSection(
    entry: RecipeCatalogEntry,
    saleSelections: List<RecipeSlotSaleSelection>,
    languageTag: String,
    onSelectCandidate: (slotIndex: Int, candidateIndex: Int) -> Unit,
) {
    val scheme = MaterialTheme.colorScheme
    val slots = entry.recipe.ingredients

    DetailSectionCard(title = stringResource(R.string.recipe_workbench_detail_ingredients_section)) {
        if (slots.isEmpty()) {
            Text(stringResource(R.string.recipe_workbench_no_fixed_ingredients), style = MaterialTheme.typography.bodySmall, color = scheme.onSurfaceVariant)
            return@DetailSectionCard
        }

        slots.forEachIndexed { idx, slot ->
            if (idx > 0) HorizontalDivider(color = scheme.outlineVariant.copy(alpha = 0.6f))
            val candidates = entry.slotCandidates.getOrNull(idx).orEmpty()
            val slotQuality = CookingQuality.fromRaw(slot.quality)
            val activeSelection = saleSelections.firstOrNull { it.slotIndex == idx }
            val repIconName = activeSelection?.selectedItem?.name ?: resolveSlotIconName(slot, candidates)
            var expanded by remember(entry.recipe.id, idx) { mutableStateOf(false) }

            Column(verticalArrangement = Arrangement.spacedBy(6.dp)) {
                Row(modifier = Modifier.fillMaxWidth(), verticalAlignment = Alignment.CenterVertically, horizontalArrangement = Arrangement.spacedBy(10.dp)) {
                    RecipeFramedIcon(itemName = repIconName, quality = slotQuality, sizeDp = 28)
                    Column(modifier = Modifier.weight(1f)) {
                        Text(
                            text = "${stringResource(R.string.recipe_workbench_detail_slot_fmt, idx + 1)} · ${slot.label}",
                            style = MaterialTheme.typography.titleSmall,
                            fontWeight = FontWeight.Medium,
                            color = scheme.onSurface,
                        )
                        if (candidates.isNotEmpty()) {
                            Text(
                                text = stringResource(R.string.recipe_workbench_detail_candidates_count_fmt, candidates.size),
                                style = MaterialTheme.typography.labelSmall,
                                color = scheme.onSurfaceVariant,
                            )
                        }
                    }
                    if (slotQuality != CookingQuality.NORMAL) {
                        val accent = recipeQualityAccentColor(slotQuality)
                        RecipeTinyPill(stringResource(qualityLabelRes(slotQuality)), accent.copy(alpha = 0.16f), accent)
                    }
                }

                if (candidates.isNotEmpty()) {
                    val visible = if (expanded) candidates else candidates.take(MAX_PREVIEW_CANDIDATES)
                    FlowRow(horizontalArrangement = Arrangement.spacedBy(6.dp), verticalArrangement = Arrangement.spacedBy(4.dp)) {
                        visible.forEachIndexed { candIdx, item ->
                            FilterChip(
                                selected = activeSelection?.selectedIndex == candIdx,
                                onClick = { onSelectCandidate(idx, candIdx) },
                                label = { Text(resolveItemDisplayName(item, languageTag), maxLines = 1, overflow = TextOverflow.Ellipsis) },
                            )
                        }
                    }
                    if (candidates.size > MAX_PREVIEW_CANDIDATES) {
                        TextButton(onClick = { expanded = !expanded }, contentPadding = PaddingValues(horizontal = 8.dp, vertical = 2.dp)) {
                            Text(
                                stringResource(
                                    if (expanded) R.string.recipe_workbench_detail_collapse_candidates
                                    else R.string.recipe_workbench_detail_show_all_candidates,
                                ),
                            )
                        }
                    }
                } else if (slot.accepts.isNotEmpty()) {
                    val fallbackLabels = remember(slot) { resolveFallbackSlotLabels(slot) }
                    if (fallbackLabels.isNotEmpty()) {
                        FlowRow(horizontalArrangement = Arrangement.spacedBy(6.dp), verticalArrangement = Arrangement.spacedBy(4.dp)) {
                            fallbackLabels.forEach { label ->
                                RecipeTinyPill(label, scheme.surfaceContainerHigh, scheme.onSurfaceVariant)
                            }
                        }
                    }
                }
            }
        }
    }
}

@OptIn(ExperimentalLayoutApi::class)
@Composable
private fun RecipeSaleCalculatorSection(
    selections: List<RecipeSlotSaleSelection>,
    estimate: RecipeSaleEstimate,
    languageTag: String,
    onOpenPicker: (slotIndex: Int) -> Unit,
    onSelectStar: (slotIndex: Int, star: Int) -> Unit,
) {
    val scheme = MaterialTheme.colorScheme

    DetailSectionCard(
        title = stringResource(R.string.recipe_workbench_detail_sale_section),
        leadingIcon = { Icon(Icons.Outlined.Calculate, null, tint = scheme.primary, modifier = Modifier.size(18.dp)) },
    ) {
        Text(stringResource(R.string.recipe_workbench_detail_sale_formula_hint), style = MaterialTheme.typography.labelSmall, color = scheme.onSurfaceVariant)
        if (!estimate.hasPricingData) {
            Text(stringResource(R.string.recipe_workbench_detail_sale_unavailable), style = MaterialTheme.typography.bodySmall, color = scheme.onSurfaceVariant)
            return@DetailSectionCard
        }

        selections.forEachIndexed { idx, sel ->
            val selected = sel.selectedItem ?: return@forEachIndexed
            if (idx > 0) HorizontalDivider(color = scheme.outlineVariant.copy(alpha = 0.55f))
            Column(verticalArrangement = Arrangement.spacedBy(6.dp)) {
                Row(modifier = Modifier.fillMaxWidth(), verticalAlignment = Alignment.CenterVertically, horizontalArrangement = Arrangement.spacedBy(8.dp)) {
                    RecipeFramedIcon(itemName = selected.name, quality = sel.slotQuality, sizeDp = 28)
                    Column(modifier = Modifier.weight(1f)) {
                        Text(resolveItemDisplayName(selected, languageTag), style = MaterialTheme.typography.bodyMedium, fontWeight = FontWeight.Medium, maxLines = 1, overflow = TextOverflow.Ellipsis)
                        Text(
                            text = stringResource(R.string.recipe_workbench_detail_sale_price_fmt, sel.unitPrice),
                            style = MaterialTheme.typography.labelSmall.copy(fontFeatureSettings = "tnum"),
                            color = scheme.primary,
                        )
                    }
                    if (sel.candidates.size > 1) {
                        TextButton(onClick = { onOpenPicker(sel.slotIndex) }, contentPadding = PaddingValues(horizontal = 8.dp, vertical = 2.dp)) {
                            Icon(Icons.Outlined.SwapHoriz, null, modifier = Modifier.size(16.dp))
                            Spacer(Modifier.size(4.dp))
                            Text(stringResource(R.string.recipe_workbench_detail_sale_pick_item))
                        }
                    }
                }
                FlowRow(
                    modifier = Modifier.fillMaxWidth(),
                    horizontalArrangement = Arrangement.spacedBy(6.dp),
                    verticalArrangement = Arrangement.spacedBy(4.dp),
                ) {
                    (1..3).forEach { star ->
                        FilterChip(
                            selected = sel.star == star,
                            onClick = { onSelectStar(sel.slotIndex, star) },
                            label = {
                                Text(
                                    text = "${stringResource(R.string.recipe_workbench_detail_sale_star_fmt, star)} · ${selected.priceForStar(star)}",
                                    style = MaterialTheme.typography.labelSmall.copy(fontFeatureSettings = "tnum"),
                                )
                            },
                        )
                    }
                    if (!selected.hasDistinctStarPrices) {
                        Text(
                            text = stringResource(R.string.recipe_workbench_detail_sale_fixed_price_hint),
                            style = MaterialTheme.typography.labelSmall,
                            color = scheme.onSurfaceVariant,
                            maxLines = 1,
                            overflow = TextOverflow.Ellipsis,
                            modifier = Modifier.align(Alignment.CenterVertically),
                        )
                    }
                }
            }
        }

        Surface(
            modifier = Modifier.fillMaxWidth(),
            shape = RoundedCornerShape(12.dp),
            color = scheme.primaryContainer.copy(alpha = 0.55f),
            border = BorderStroke(1.dp, scheme.primary.copy(alpha = 0.35f)),
        ) {
            Column(
                modifier = Modifier.fillMaxWidth().padding(horizontal = 12.dp, vertical = 10.dp),
                verticalArrangement = Arrangement.spacedBy(6.dp),
            ) {
                Row(
                    modifier = Modifier.fillMaxWidth(),
                    verticalAlignment = Alignment.CenterVertically,
                    horizontalArrangement = Arrangement.SpaceBetween,
                ) {
                    Column(verticalArrangement = Arrangement.spacedBy(2.dp)) {
                        Text(stringResource(R.string.recipe_workbench_detail_sale_raw_total), style = MaterialTheme.typography.labelSmall, color = scheme.onSurfaceVariant)
                        Text(
                            text = stringResource(R.string.recipe_workbench_detail_sale_price_fmt, estimate.rawIngredientTotal),
                            style = MaterialTheme.typography.titleSmall.copy(fontWeight = FontWeight.SemiBold, fontFeatureSettings = "tnum"),
                            color = scheme.onSurface,
                        )
                    }
                    Column(horizontalAlignment = Alignment.End, verticalArrangement = Arrangement.spacedBy(2.dp)) {
                        Text(stringResource(R.string.recipe_workbench_detail_sale_perfect_price), style = MaterialTheme.typography.labelSmall, color = scheme.onSurfaceVariant)
                        Row(verticalAlignment = Alignment.CenterVertically, horizontalArrangement = Arrangement.spacedBy(6.dp)) {
                            Text(
                                text = stringResource(R.string.recipe_workbench_detail_sale_price_fmt, estimate.perfectSalePrice),
                                style = MaterialTheme.typography.titleMedium.copy(fontWeight = FontWeight.Bold, fontFeatureSettings = "tnum"),
                                color = scheme.primary,
                            )
                            RecipeTinyPill(
                                text = stringResource(R.string.recipe_workbench_detail_sale_profit_fmt, estimate.profitDelta),
                                containerColor = scheme.primary.copy(alpha = 0.16f),
                                contentColor = scheme.primary,
                            )
                        }
                    }
                }
                Text(
                    text = stringResource(
                        R.string.recipe_workbench_detail_sale_cost_profit_fmt,
                        estimate.cookingCostTotal,
                        formatSignedCoins(estimate.netProfit),
                    ),
                    style = MaterialTheme.typography.labelSmall.copy(fontFeatureSettings = "tnum"),
                    color = if (estimate.netProfit >= 0) scheme.primary else scheme.error,
                )
            }
        }
    }
}

@OptIn(ExperimentalLayoutApi::class)
@Composable
private fun RecipeGiftReactionsSection(reactions: List<CookingGiftReaction>, languageTag: String) {
    val scheme = MaterialTheme.colorScheme
    val isDark = scheme.surface.luminance() < 0.5f

    DetailSectionCard(
        title = stringResource(R.string.recipe_workbench_detail_gifts_section),
        leadingIcon = { Icon(Icons.Outlined.CardGiftcard, null, tint = scheme.primary, modifier = Modifier.size(18.dp)) },
    ) {
        reactions.forEach { reaction ->
            val neighborRes = neighborNameRes(reaction.neighborId)
            val neighborLabel = if (neighborRes != null) stringResource(neighborRes) else reaction.neighborId
            Row(modifier = Modifier.fillMaxWidth(), verticalAlignment = Alignment.CenterVertically, horizontalArrangement = Arrangement.spacedBy(8.dp)) {
                Text(neighborLabel, style = MaterialTheme.typography.bodyMedium, fontWeight = FontWeight.SemiBold, color = scheme.onSurface, modifier = Modifier.widthIn(min = 64.dp))
                FlowRow(modifier = Modifier.weight(1f), horizontalArrangement = Arrangement.spacedBy(6.dp), verticalArrangement = Arrangement.spacedBy(4.dp)) {
                    reaction.rules.forEach { rule ->
                        val kind = parseGiftReactionKind(rule.response)
                        val kindLabel = giftReactionLabelRes(kind)?.let { stringResource(it) } ?: rule.response
                        val reason = rule.names.resolve(languageTag)
                        val text = if (reason.isNotBlank()) "$kindLabel · $reason" else kindLabel
                        val (bg, fg) = when (kind) {
                            GiftReactionKind.LOVE -> if (isDark) Color(0xFF831843).copy(alpha = 0.55f) to Color(0xFFF9A8D4) else Color(0xFFFCE7F3) to Color(0xFFBE185D)
                            GiftReactionKind.LIKE -> if (isDark) Color(0xFF14532D).copy(alpha = 0.55f) to Color(0xFF86EFAC) else Color(0xFFDCFCE7) to Color(0xFF15803D)
                            GiftReactionKind.DISLIKE -> scheme.errorContainer to scheme.onErrorContainer
                            GiftReactionKind.OTHER -> scheme.surfaceContainerHigh to scheme.onSurfaceVariant
                        }
                        RecipeTinyPill(text = text, containerColor = bg, contentColor = fg)
                    }
                }
            }
        }
    }
}

@Composable
private fun SlotCandidatePickerDialog(
    selection: RecipeSlotSaleSelection,
    languageTag: String,
    onSelect: (Int) -> Unit,
    onDismiss: () -> Unit,
) {
    var search by remember { mutableStateOf("") }
    val indexedCandidates = remember(selection.candidates, search) {
        val q = search.trim().lowercase(Locale.ROOT)
        selection.candidates.mapIndexedNotNull { idx, item ->
            val matched = q.isEmpty() || item.name.lowercase(Locale.ROOT).contains(q) || item.enName.lowercase(Locale.ROOT).contains(q)
            if (matched) idx to item else null
        }
    }

    Dialog(onDismissRequest = onDismiss) {
        Surface(
            modifier = Modifier.fillMaxWidth().heightIn(max = 520.dp),
            shape = RoundedCornerShape(18.dp),
            color = MaterialTheme.colorScheme.surface,
            tonalElevation = 6.dp,
            border = BorderStroke(1.dp, MaterialTheme.colorScheme.outlineVariant),
        ) {
            Column(modifier = Modifier.fillMaxWidth().padding(14.dp), verticalArrangement = Arrangement.spacedBy(10.dp)) {
                Text(stringResource(R.string.recipe_workbench_detail_sale_picker_title_fmt, selection.slotIndex + 1), style = MaterialTheme.typography.titleMedium, fontWeight = FontWeight.SemiBold)
                OutlinedTextField(
                    value = search,
                    onValueChange = { search = it },
                    placeholder = { Text(stringResource(R.string.recipe_workbench_detail_sale_picker_search)) },
                    leadingIcon = { Icon(Icons.Outlined.Search, null, Modifier.size(18.dp)) },
                    singleLine = true,
                    shape = RoundedCornerShape(10.dp),
                    modifier = Modifier.fillMaxWidth(),
                )
                LazyColumn(modifier = Modifier.weight(1f, fill = false).fillMaxWidth(), verticalArrangement = Arrangement.spacedBy(4.dp)) {
                    itemsIndexed(indexedCandidates, key = { _, pair -> pair.second.id }) { _, (origIdx, item) ->
                        SlotCandidateRow(item, origIdx == selection.selectedIndex, languageTag) { onSelect(origIdx) }
                    }
                }
                Row(modifier = Modifier.fillMaxWidth(), horizontalArrangement = Arrangement.End) {
                    TextButton(onClick = onDismiss) { Text(stringResource(R.string.recipe_workbench_detail_close)) }
                }
            }
        }
    }
}

@Composable
private fun SlotCandidateRow(item: CookingItemSpec, selected: Boolean, languageTag: String, onClick: () -> Unit) {
    val scheme = MaterialTheme.colorScheme
    Row(
        modifier = Modifier
            .fillMaxWidth()
            .clip(RoundedCornerShape(10.dp))
            .background(if (selected) scheme.secondaryContainer else Color.Transparent)
            .clickable(onClick = onClick)
            .padding(horizontal = 8.dp, vertical = 6.dp),
        verticalAlignment = Alignment.CenterVertically,
        horizontalArrangement = Arrangement.spacedBy(10.dp),
    ) {
        HandbookItemIcon(itemName = item.name, size = 28.dp, contentDescription = item.name) {
            Icon(Icons.Outlined.RestaurantMenu, null, tint = scheme.onSurfaceVariant, modifier = Modifier.size(16.dp))
        }
        Column(modifier = Modifier.weight(1f)) {
            Text(resolveItemDisplayName(item, languageTag), style = MaterialTheme.typography.bodyMedium, fontWeight = if (selected) FontWeight.SemiBold else FontWeight.Normal, maxLines = 1, overflow = TextOverflow.Ellipsis)
            Text("1★ ${item.star1Price} / 2★ ${item.star2Price} / 3★ ${item.star3Price}", style = MaterialTheme.typography.labelSmall.copy(fontFeatureSettings = "tnum"), color = scheme.onSurfaceVariant)
        }
    }
}

@Composable
private fun DetailSectionCard(title: String, leadingIcon: (@Composable () -> Unit)? = null, content: @Composable () -> Unit) {
    Card(
        modifier = Modifier.fillMaxWidth(),
        shape = RoundedCornerShape(14.dp),
        colors = CardDefaults.cardColors(containerColor = MaterialTheme.colorScheme.surfaceContainerLow),
        border = BorderStroke(1.dp, MaterialTheme.colorScheme.outlineVariant),
    ) {
        Column(modifier = Modifier.fillMaxWidth().padding(12.dp), verticalArrangement = Arrangement.spacedBy(8.dp)) {
            Row(verticalAlignment = Alignment.CenterVertically, horizontalArrangement = Arrangement.spacedBy(6.dp)) {
                leadingIcon?.invoke()
                Text(title, style = MaterialTheme.typography.titleSmall, fontWeight = FontWeight.SemiBold)
            }
            content()
        }
    }
}

@Composable
private fun MetricMiniCard(label: String, value: String, modifier: Modifier = Modifier) {
    Surface(modifier = modifier, shape = RoundedCornerShape(10.dp), color = MaterialTheme.colorScheme.surfaceContainerHigh) {
        Column(
            modifier = Modifier.padding(horizontal = 8.dp, vertical = 6.dp),
            horizontalAlignment = Alignment.CenterHorizontally,
            verticalArrangement = Arrangement.spacedBy(2.dp),
        ) {
            Text(label, style = MaterialTheme.typography.labelSmall, color = MaterialTheme.colorScheme.onSurfaceVariant)
            Text(value, style = MaterialTheme.typography.titleSmall.copy(fontWeight = FontWeight.Bold, fontFeatureSettings = "tnum"), color = MaterialTheme.colorScheme.onSurface)
        }
    }
}
