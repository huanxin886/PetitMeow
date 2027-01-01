package com.aliothmoon.maafw.ui.options

import androidx.compose.foundation.BorderStroke
import androidx.compose.foundation.layout.Arrangement
import androidx.compose.foundation.layout.Column
import androidx.compose.foundation.layout.ExperimentalLayoutApi
import androidx.compose.foundation.layout.FlowRow
import androidx.compose.foundation.layout.Row
import androidx.compose.foundation.layout.fillMaxWidth
import androidx.compose.foundation.layout.padding
import androidx.compose.foundation.layout.size
import androidx.compose.foundation.shape.RoundedCornerShape
import androidx.compose.foundation.text.KeyboardActions
import androidx.compose.foundation.text.KeyboardOptions
import androidx.compose.material.icons.Icons
import androidx.compose.material.icons.outlined.RestaurantMenu
import androidx.compose.material.icons.rounded.Add
import androidx.compose.material.icons.rounded.Close
import androidx.compose.material.icons.rounded.KeyboardArrowDown
import androidx.compose.material.icons.rounded.KeyboardArrowUp
import androidx.compose.material.icons.rounded.Remove
import androidx.compose.material3.FilledTonalButton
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
import androidx.compose.runtime.collectAsState
import androidx.compose.runtime.getValue
import androidx.compose.runtime.mutableStateOf
import androidx.compose.runtime.remember
import androidx.compose.runtime.saveable.rememberSaveable
import androidx.compose.runtime.setValue
import androidx.compose.ui.Alignment
import androidx.compose.ui.Modifier
import androidx.compose.ui.platform.LocalContext
import androidx.compose.ui.res.stringResource
import androidx.compose.ui.text.font.FontWeight
import androidx.compose.ui.text.input.ImeAction
import androidx.compose.ui.unit.dp
import com.aliothmoon.maafw.MaaFwApp
import com.aliothmoon.maafw.R
import com.aliothmoon.maafw.cooking.COOKING_PLAN_FIELD_NAME
import com.aliothmoon.maafw.cooking.COOKING_UNLIMITED_PORTIONS
import com.aliothmoon.maafw.cooking.CookingAppliance
import com.aliothmoon.maafw.cooking.CookingBackpackState
import com.aliothmoon.maafw.cooking.CookingBackpackStore
import com.aliothmoon.maafw.cooking.CookingPlanEntry
import com.aliothmoon.maafw.cooking.CookingPlanFilter
import com.aliothmoon.maafw.cooking.CookingPlanner
import com.aliothmoon.maafw.cooking.CookingProficiencyThresholds
import com.aliothmoon.maafw.cooking.CookingRecipe
import com.aliothmoon.maafw.cooking.MAX_COOKING_PLAN_ENTRIES
import com.aliothmoon.maafw.cooking.MAX_COOKING_PLAN_ROUNDS
import com.aliothmoon.maafw.cooking.RoundBound
import com.aliothmoon.maafw.domain.OptionEditorState
import com.aliothmoon.maafw.domain.OptionValue
import com.aliothmoon.maafw.theme.MaaDesignTokens
import com.aliothmoon.maafw.ui.components.MaaChoiceChip
import kotlinx.coroutines.Dispatchers
import kotlinx.coroutines.withContext

/**
 * 烹饪食谱计划编辑器（渲染于 `OptionEditor` 的 `Cooking_Plan` 分派分支）。
 *
 * 支持：
 * 1. 计划总览与顺序/轮数手动调整（留空时沿用当前已选菜谱）；
 * 2. 按厨具筛选与关键词检索离线食谱目录（165 道菜谱）并一键加入计划；
 * 3. 自定义输入菜谱名，适配游戏后续新增食谱。
 */
@OptIn(ExperimentalLayoutApi::class)
@Composable
fun CookingPlanEditor(
    option: OptionEditorState,
    locked: Boolean,
    onSetOption: (String, OptionValue) -> Unit,
    modifier: Modifier = Modifier,
    backpackStore: CookingBackpackStore? = null,
    onOpenRecipeWorkbench: (() -> Unit)? = null,
) {
    val context = LocalContext.current
    val effectiveBackpackStore = remember(context, backpackStore) {
        backpackStore ?: (context.applicationContext as? MaaFwApp)?.getOrCreateCookingBackpackStore()
    }
    // 将已解包食谱目录与熟练度份数阈值读取移出同步组合路径，避免主线程卡顿（与 RecipeWorkbenchScreen 对齐）。
    var catalog by remember { mutableStateOf<List<CookingRecipe>>(emptyList()) }
    var proficiencyThresholds by remember { mutableStateOf(CookingProficiencyThresholds.DEFAULT) }
    LaunchedEffect(context) {
        val (loadedCatalog, loadedThresholds) = withContext(Dispatchers.IO) {
            CookingPlanner.loadCatalogFromAssets(context) to
                CookingPlanner.loadProficiencyThresholdsFromAssets(context)
        }
        catalog = loadedCatalog
        proficiencyThresholds = loadedThresholds
    }
    val catalogById = remember(catalog) { catalog.associateBy { it.id } }

    val field = option.inputs.firstOrNull()
    val fieldName = field?.name ?: COOKING_PLAN_FIELD_NAME
    val rawValue = field?.value.orEmpty()
    val planDocument = remember(rawValue) { CookingPlanner.parsePlanDocument(rawValue) }
    val entries = planDocument.entries
    val preview = remember(entries, catalog) { CookingPlanner.previewPlan(entries, catalog) }

    var selectedAppliance by rememberSaveable { mutableStateOf(CookingAppliance.ANY) }
    var searchQuery by rememberSaveable { mutableStateOf("") }
    var customRecipeInput by rememberSaveable { mutableStateOf("") }
    var customErrorRes by remember { mutableStateOf<Int?>(null) }

    fun commit(updated: List<CookingPlanEntry>) {
        // 保留既有文档级字段（如 reserves / ingredientGroups / crabGuardEnabled），空条目列表序列化为空串。
        val serialized = if (updated.isEmpty()) {
            ""
        } else {
            CookingPlanner.serializePlanDocument(planDocument.copy(entries = updated))
        }
        val mergedInputs = if (option.inputs.isEmpty()) {
            mapOf(fieldName to serialized)
        } else {
            option.inputs.associate { f ->
                f.name to (if (f.name == fieldName) serialized else f.value)
            }
        }
        onSetOption(option.name, OptionValue.Inputs(mergedInputs))
    }

    fun addOrIncrement(recipeId: String, appliance: CookingAppliance) {
        val idx = entries.indexOfFirst { it.recipeId == recipeId }
        if (idx >= 0) {
            val existing = entries[idx]
            val nextRounds = (existing.rounds + 1).coerceAtMost(MAX_COOKING_PLAN_ROUNDS)
            commit(entries.toMutableList().apply { this[idx] = existing.copy(rounds = nextRounds) })
        } else if (entries.size < MAX_COOKING_PLAN_ENTRIES) {
            commit(entries + CookingPlanEntry(recipeId = recipeId, appliance = appliance, rounds = 1))
        } else {
            customErrorRes = R.string.cook_plan_error_limit_fmt
        }
    }

    fun submitCustomRecipe() {
        val clean = CookingPlanner.sanitizeRecipeName(customRecipeInput)
        if (clean == null) {
            customErrorRes = R.string.cook_plan_error_invalid_name
            return
        }
        customErrorRes = null
        addOrIncrement(clean, selectedAppliance)
        customRecipeInput = ""
    }

    val filteredRecipes = remember(catalog, selectedAppliance, searchQuery) {
        CookingPlanner.filterRecipes(
            catalog = catalog,
            filter = CookingPlanFilter(
                appliance = selectedAppliance.takeIf { it != CookingAppliance.ANY },
                query = searchQuery,
            ),
        ).take(16)
    }

    Column(
        modifier = modifier.fillMaxWidth(),
        verticalArrangement = Arrangement.spacedBy(MaaDesignTokens.Spacing.sm),
    ) {
        // ---- 0. 背包联动策略实时摘要（跟随当前账号 CookingBackpackStore 自动更新） ----
        if (effectiveBackpackStore != null) {
            val backpackState by effectiveBackpackStore.state.collectAsState()
            val backpackSummary = remember(backpackState) {
                summarizeCookingBackpackStatus(backpackState)
            }
            CookingBackpackLiveStatusBanner(
                summary = backpackSummary,
                onOpenRecipeWorkbench = onOpenRecipeWorkbench,
            )
        }

        // ---- 1. 计划总览与清空操作 ----
        Row(
            modifier = Modifier.fillMaxWidth(),
            verticalAlignment = Alignment.CenterVertically,
            horizontalArrangement = Arrangement.SpaceBetween,
        ) {
            Text(
                text = stringResource(
                    R.string.cook_plan_summary_fmt,
                    preview.entries.size,
                    preview.totalRounds,
                    preview.estimatedStamina,
                ),
                style = MaterialTheme.typography.titleSmall,
                color = MaterialTheme.colorScheme.onSurface,
            )
            if (entries.isNotEmpty()) {
                TextButton(
                    onClick = {
                        customErrorRes = null
                        commit(emptyList())
                    },
                    enabled = !locked,
                ) {
                    Text(stringResource(R.string.cook_plan_action_clear))
                }
            }
        }

        if (entries.isEmpty()) {
            Text(
                text = stringResource(R.string.cook_plan_empty_hint),
                style = MaterialTheme.typography.bodySmall,
                color = MaterialTheme.colorScheme.onSurfaceVariant,
            )
        } else {
            Column(verticalArrangement = Arrangement.spacedBy(MaaDesignTokens.Spacing.xs)) {
                entries.forEachIndexed { index, entry ->
                    CookingPlanEntryRow(
                        entry = entry,
                        recipe = catalogById[entry.recipeId],
                        proficiencyThresholds = proficiencyThresholds,
                        canMoveUp = index > 0,
                        canMoveDown = index < entries.lastIndex,
                        locked = locked,
                        onAdjustRounds = { delta ->
                            val baseRounds = if (entry.unlimited || entry.rounds == COOKING_UNLIMITED_PORTIONS) 1 else entry.rounds
                            val next = (baseRounds + delta).coerceIn(1, MAX_COOKING_PLAN_ROUNDS)
                            commit(
                                entries.toMutableList().apply {
                                    this[index] = entry.copy(rounds = next, unlimited = false)
                                },
                            )
                        },
                        onToggleUnlimited = {
                            val nextUnlimited = !(entry.unlimited || entry.rounds == COOKING_UNLIMITED_PORTIONS)
                            commit(
                                entries.toMutableList().apply {
                                    this[index] = entry.copy(
                                        rounds = if (nextUnlimited) COOKING_UNLIMITED_PORTIONS else 1,
                                        unlimited = nextUnlimited,
                                    )
                                },
                            )
                        },
                        onMove = { delta ->
                            val target = index + delta
                            if (target in entries.indices) {
                                val copy = entries.toMutableList()
                                val item = copy.removeAt(index)
                                copy.add(target, item)
                                commit(copy)
                            }
                        },
                        onRemove = {
                            commit(entries.toMutableList().apply { removeAt(index) })
                        },
                    )
                }
            }
        }

        HorizontalDivider(color = MaterialTheme.colorScheme.outlineVariant)

        // ---- 2. 厨具筛选与离线菜谱目录快选 ----
        Text(
            text = stringResource(R.string.cook_plan_catalog_title_fmt, catalog.size),
            style = MaterialTheme.typography.labelLarge,
            color = MaterialTheme.colorScheme.onSurface,
        )
        FlowRow(
            horizontalArrangement = Arrangement.spacedBy(MaaDesignTokens.Spacing.xs),
            verticalArrangement = Arrangement.spacedBy(MaaDesignTokens.Spacing.xs),
        ) {
            listOf(
                CookingAppliance.ANY to R.string.cook_plan_appliance_any,
                CookingAppliance.POT to R.string.cook_plan_appliance_pot,
                CookingAppliance.OVEN to R.string.cook_plan_appliance_oven,
                CookingAppliance.JUICER to R.string.cook_plan_appliance_juicer,
            ).forEach { (appliance, labelRes) ->
                MaaChoiceChip(
                    selected = selectedAppliance == appliance,
                    onClick = { selectedAppliance = appliance },
                    label = stringResource(labelRes),
                    enabled = !locked,
                )
            }
        }

        OutlinedTextField(
            value = searchQuery,
            onValueChange = { searchQuery = it },
            label = { Text(stringResource(R.string.cook_plan_search_label)) },
            singleLine = true,
            enabled = !locked,
            modifier = Modifier.fillMaxWidth(),
        )

        if (filteredRecipes.isNotEmpty()) {
            FlowRow(
                horizontalArrangement = Arrangement.spacedBy(MaaDesignTokens.Spacing.xs),
                verticalArrangement = Arrangement.spacedBy(MaaDesignTokens.Spacing.xs),
            ) {
                filteredRecipes.forEach { recipe ->
                    val inPlan = entries.any { it.recipeId == recipe.id }
                    MaaChoiceChip(
                        selected = inPlan,
                        onClick = { addOrIncrement(recipe.id, recipe.appliance) },
                        label = recipe.name,
                        enabled = !locked,
                    )
                }
            }
        }

        // ---- 3. 自定义菜谱名添加 ----
        Row(
            modifier = Modifier.fillMaxWidth(),
            verticalAlignment = Alignment.CenterVertically,
            horizontalArrangement = Arrangement.spacedBy(MaaDesignTokens.Spacing.xs),
        ) {
            OutlinedTextField(
                value = customRecipeInput,
                onValueChange = {
                    customRecipeInput = it
                    customErrorRes = null
                },
                label = { Text(stringResource(R.string.cook_plan_custom_label)) },
                supportingText = customErrorRes?.let { resId ->
                    {
                        val msg = if (resId == R.string.cook_plan_error_limit_fmt) {
                            stringResource(resId, MAX_COOKING_PLAN_ENTRIES)
                        } else {
                            stringResource(resId)
                        }
                        Text(msg)
                    }
                },
                isError = customErrorRes != null,
                singleLine = true,
                enabled = !locked,
                keyboardOptions = KeyboardOptions(imeAction = ImeAction.Done),
                keyboardActions = KeyboardActions(onDone = { submitCustomRecipe() }),
                modifier = Modifier.weight(1f),
            )
            FilledTonalButton(
                onClick = { submitCustomRecipe() },
                enabled = !locked && customRecipeInput.isNotBlank(),
            ) {
                Icon(
                    imageVector = Icons.Rounded.Add,
                    contentDescription = null,
                    modifier = Modifier.size(18.dp),
                )
                Text(stringResource(R.string.cook_plan_action_add))
            }
        }
    }
}

@Composable
private fun CookingPlanEntryRow(
    entry: CookingPlanEntry,
    recipe: CookingRecipe? = null,
    proficiencyThresholds: CookingProficiencyThresholds = CookingProficiencyThresholds.DEFAULT,
    canMoveUp: Boolean,
    canMoveDown: Boolean,
    locked: Boolean,
    onAdjustRounds: (Int) -> Unit,
    onToggleUnlimited: () -> Unit,
    onMove: (Int) -> Unit,
    onRemove: () -> Unit,
) {
    val isUnlimited = entry.unlimited || entry.rounds == COOKING_UNLIMITED_PORTIONS
    val unmasteredEstimate = remember(entry, recipe, proficiencyThresholds) {
        if (!isUnlimited && entry.mastered == false && recipe != null) {
            CookingPlanner.estimateRecipeRounds(
                recipe = recipe,
                portions = entry.rounds,
                proficiency = 1,
                thresholds = proficiencyThresholds,
            )
        } else {
            null
        }
    }
    Surface(
        shape = RoundedCornerShape(10.dp),
        color = MaterialTheme.colorScheme.surfaceContainerLow,
        border = BorderStroke(1.dp, MaterialTheme.colorScheme.outlineVariant),
        modifier = Modifier.fillMaxWidth(),
    ) {
        Row(
            modifier = Modifier
                .fillMaxWidth()
                .padding(horizontal = MaaDesignTokens.Spacing.sm, vertical = MaaDesignTokens.Spacing.xxs),
            verticalAlignment = Alignment.CenterVertically,
            horizontalArrangement = Arrangement.SpaceBetween,
        ) {
            Column(modifier = Modifier.weight(1f)) {
                Text(
                    text = entry.recipeName.ifBlank { entry.recipeId },
                    style = MaterialTheme.typography.bodyMedium,
                    fontWeight = FontWeight.Medium,
                    color = MaterialTheme.colorScheme.onSurface,
                )
                Text(
                    text = when {
                        isUnlimited -> stringResource(
                            R.string.cook_plan_entry_unlimited_fmt,
                            applianceLabel(entry.appliance),
                        )
                        unmasteredEstimate != null && unmasteredEstimate.bound == RoundBound.MOST -> stringResource(
                            R.string.cook_plan_entry_rounds_most_fmt,
                            applianceLabel(entry.appliance),
                            unmasteredEstimate.rounds,
                        )
                        unmasteredEstimate != null && unmasteredEstimate.bound == RoundBound.ABOUT -> stringResource(
                            R.string.cook_plan_entry_rounds_about_fmt,
                            applianceLabel(entry.appliance),
                            unmasteredEstimate.rounds,
                        )
                        else -> stringResource(
                            R.string.cook_plan_entry_meta_fmt,
                            applianceLabel(entry.appliance),
                            unmasteredEstimate?.rounds ?: entry.rounds,
                        )
                    },
                    style = MaterialTheme.typography.bodySmall,
                    color = MaterialTheme.colorScheme.onSurfaceVariant,
                )
            }
            Row(verticalAlignment = Alignment.CenterVertically) {
                TextButton(
                    onClick = onToggleUnlimited,
                    enabled = !locked,
                ) {
                    Text(
                        text = "\u221E",
                        color = if (isUnlimited) {
                            MaterialTheme.colorScheme.primary
                        } else {
                            MaterialTheme.colorScheme.onSurfaceVariant
                        },
                    )
                }
                IconButton(
                    onClick = { onAdjustRounds(-1) },
                    enabled = !locked && !isUnlimited && entry.rounds > 1,
                    modifier = Modifier.size(32.dp),
                ) {
                    Icon(
                        imageVector = Icons.Rounded.Remove,
                        contentDescription = stringResource(R.string.cook_plan_action_dec_rounds),
                        modifier = Modifier.size(16.dp),
                    )
                }
                IconButton(
                    onClick = { onAdjustRounds(1) },
                    enabled = !locked && !isUnlimited && entry.rounds < MAX_COOKING_PLAN_ROUNDS,
                    modifier = Modifier.size(32.dp),
                ) {
                    Icon(
                        imageVector = Icons.Rounded.Add,
                        contentDescription = stringResource(R.string.cook_plan_action_inc_rounds),
                        modifier = Modifier.size(16.dp),
                    )
                }
                IconButton(
                    onClick = { onMove(-1) },
                    enabled = !locked && canMoveUp,
                    modifier = Modifier.size(32.dp),
                ) {
                    Icon(
                        imageVector = Icons.Rounded.KeyboardArrowUp,
                        contentDescription = stringResource(R.string.cook_plan_action_move_up),
                        modifier = Modifier.size(16.dp),
                    )
                }
                IconButton(
                    onClick = { onMove(1) },
                    enabled = !locked && canMoveDown,
                    modifier = Modifier.size(32.dp),
                ) {
                    Icon(
                        imageVector = Icons.Rounded.KeyboardArrowDown,
                        contentDescription = stringResource(R.string.cook_plan_action_move_down),
                        modifier = Modifier.size(16.dp),
                    )
                }
                IconButton(
                    onClick = onRemove,
                    enabled = !locked,
                    modifier = Modifier.size(32.dp),
                ) {
                    Icon(
                        imageVector = Icons.Rounded.Close,
                        contentDescription = stringResource(R.string.cook_plan_action_remove_desc, entry.recipeId),
                        modifier = Modifier.size(16.dp),
                    )
                }
            }
        }
    }
}

@Composable
private fun applianceLabel(appliance: CookingAppliance): String {
    return when (appliance) {
        CookingAppliance.POT -> stringResource(R.string.cook_plan_appliance_pot)
        CookingAppliance.OVEN -> stringResource(R.string.cook_plan_appliance_oven)
        CookingAppliance.JUICER -> stringResource(R.string.cook_plan_appliance_juicer)
        CookingAppliance.ANY -> stringResource(R.string.cook_plan_appliance_any)
    }
}

/** 烹饪计划编辑器顶部展示的背包策略实时摘要。 */
internal data class CookingBackpackEditorSummary(
    val stockedIngredientCount: Int,
    val reserveRuleCount: Int,
    val ingredientGroupCount: Int,
    val crabGuardEnabled: Boolean,
    val hasSyncedInventory: Boolean,
    val excludedItemCount: Int = 0,
)

internal fun summarizeCookingBackpackStatus(state: CookingBackpackState): CookingBackpackEditorSummary {
    val stockedCount = state.ingredients.count { (_, counts) -> counts.any { it > 0 } }
    val reserveCount = state.reserves.count { (_, rule) -> !rule.isEmpty }
    val excludedCount = state.excludedItems.count { it.isNotBlank() }
    return CookingBackpackEditorSummary(
        stockedIngredientCount = stockedCount,
        reserveRuleCount = reserveCount,
        ingredientGroupCount = state.ingredientGroups.size,
        crabGuardEnabled = state.crabGuardEnabled,
        hasSyncedInventory = stockedCount > 0 || state.updatedAtMs > 0L,
        excludedItemCount = excludedCount,
    )
}

@OptIn(ExperimentalLayoutApi::class)
@Composable
private fun CookingBackpackLiveStatusBanner(
    summary: CookingBackpackEditorSummary,
    onOpenRecipeWorkbench: (() -> Unit)?,
    modifier: Modifier = Modifier,
) {
    val scheme = MaterialTheme.colorScheme
    Surface(
        modifier = modifier.fillMaxWidth(),
        shape = RoundedCornerShape(10.dp),
        color = scheme.surfaceContainerLow,
        border = BorderStroke(1.dp, scheme.outlineVariant),
    ) {
        Column(
            modifier = Modifier
                .fillMaxWidth()
                .padding(horizontal = MaaDesignTokens.Spacing.sm, vertical = MaaDesignTokens.Spacing.xs),
            verticalArrangement = Arrangement.spacedBy(MaaDesignTokens.Spacing.xxs),
        ) {
            Row(
                modifier = Modifier.fillMaxWidth(),
                verticalAlignment = Alignment.CenterVertically,
                horizontalArrangement = Arrangement.SpaceBetween,
            ) {
                Row(
                    verticalAlignment = Alignment.CenterVertically,
                    horizontalArrangement = Arrangement.spacedBy(MaaDesignTokens.Spacing.xs),
                ) {
                    Icon(
                        imageVector = Icons.Outlined.RestaurantMenu,
                        contentDescription = null,
                        tint = scheme.primary,
                        modifier = Modifier.size(16.dp),
                    )
                    Text(
                        text = stringResource(R.string.cook_plan_backpack_banner_title),
                        style = MaterialTheme.typography.labelLarge,
                        fontWeight = FontWeight.SemiBold,
                        color = scheme.onSurface,
                    )
                }
                if (onOpenRecipeWorkbench != null) {
                    TextButton(onClick = onOpenRecipeWorkbench) {
                        Text(stringResource(R.string.cook_plan_open_workbench))
                    }
                }
            }

            FlowRow(
                horizontalArrangement = Arrangement.spacedBy(MaaDesignTokens.Spacing.xs),
                verticalArrangement = Arrangement.spacedBy(MaaDesignTokens.Spacing.xxs),
                itemVerticalAlignment = Alignment.CenterVertically,
            ) {
                Text(
                    text = if (summary.hasSyncedInventory) {
                        stringResource(
                            R.string.cook_plan_backpack_synced_fmt,
                            summary.stockedIngredientCount,
                            summary.reserveRuleCount,
                            summary.ingredientGroupCount,
                        )
                    } else {
                        stringResource(
                            R.string.cook_plan_backpack_unsynced_fmt,
                            summary.reserveRuleCount,
                            summary.ingredientGroupCount,
                        )
                    },
                    style = MaterialTheme.typography.bodySmall,
                    color = scheme.onSurfaceVariant,
                )
                Surface(
                    shape = RoundedCornerShape(6.dp),
                    color = if (summary.crabGuardEnabled) {
                        scheme.primaryContainer
                    } else {
                        scheme.surfaceContainerHigh
                    },
                ) {
                    Text(
                        text = stringResource(
                            if (summary.crabGuardEnabled) {
                                R.string.cook_plan_crab_guard_on
                            } else {
                                R.string.cook_plan_crab_guard_off
                            },
                        ),
                        style = MaterialTheme.typography.labelSmall,
                        color = if (summary.crabGuardEnabled) {
                            scheme.onPrimaryContainer
                        } else {
                            scheme.onSurfaceVariant
                        },
                        modifier = Modifier.padding(horizontal = 6.dp, vertical = 2.dp),
                    )
                }
                Surface(
                    shape = RoundedCornerShape(6.dp),
                    color = if (summary.excludedItemCount > 0) {
                        scheme.errorContainer
                    } else {
                        scheme.surfaceContainerHigh
                    },
                ) {
                    Text(
                        text = stringResource(
                            R.string.cook_plan_excluded_items_fmt,
                            summary.excludedItemCount,
                        ),
                        style = MaterialTheme.typography.labelSmall,
                        color = if (summary.excludedItemCount > 0) {
                            scheme.onErrorContainer
                        } else {
                            scheme.onSurfaceVariant
                        },
                        modifier = Modifier.padding(horizontal = 6.dp, vertical = 2.dp),
                    )
                }
            }

            Text(
                text = stringResource(R.string.cook_plan_backpack_auto_inject_hint),
                style = MaterialTheme.typography.labelSmall,
                color = scheme.onSurfaceVariant,
            )
        }
    }
}
