package com.aliothmoon.maafw.ui.cooking

import androidx.annotation.StringRes
import androidx.compose.foundation.BorderStroke
import androidx.compose.foundation.layout.Arrangement
import androidx.compose.foundation.layout.Column
import androidx.compose.foundation.layout.ExperimentalLayoutApi
import androidx.compose.foundation.layout.FlowRow
import androidx.compose.foundation.layout.PaddingValues
import androidx.compose.foundation.layout.Row
import androidx.compose.foundation.layout.Spacer
import androidx.compose.foundation.layout.fillMaxWidth
import androidx.compose.foundation.layout.padding
import androidx.compose.foundation.layout.size
import androidx.compose.foundation.layout.width
import androidx.compose.foundation.rememberScrollState
import androidx.compose.foundation.shape.RoundedCornerShape
import androidx.compose.foundation.verticalScroll
import androidx.compose.material.icons.Icons
import androidx.compose.material.icons.outlined.Add
import androidx.compose.material.icons.outlined.AutoAwesome
import androidx.compose.material.icons.outlined.Check
import androidx.compose.material.icons.outlined.Explore
import androidx.compose.material.icons.outlined.Inventory2
import androidx.compose.material.icons.outlined.Lightbulb
import androidx.compose.material.icons.outlined.MenuBook
import androidx.compose.material.icons.outlined.PlayArrow
import androidx.compose.material.icons.outlined.Remove
import androidx.compose.material.icons.outlined.Shield
import androidx.compose.material.icons.outlined.Stop
import androidx.compose.material.icons.outlined.WarningAmber
import androidx.compose.material3.Card
import androidx.compose.material3.CardDefaults
import androidx.compose.material3.FilledTonalButton
import androidx.compose.material3.FilterChip
import androidx.compose.material3.HorizontalDivider
import androidx.compose.material3.Icon
import androidx.compose.material3.IconButton
import androidx.compose.material3.MaterialTheme
import androidx.compose.material3.Surface
import androidx.compose.material3.Switch
import androidx.compose.material3.Text
import androidx.compose.runtime.Composable
import androidx.compose.runtime.collectAsState
import androidx.compose.runtime.getValue
import androidx.compose.runtime.mutableStateOf
import androidx.compose.runtime.remember
import androidx.compose.runtime.setValue
import androidx.compose.ui.Alignment
import androidx.compose.ui.Modifier
import androidx.compose.ui.graphics.Color
import androidx.compose.ui.res.stringResource
import androidx.compose.ui.text.font.FontWeight
import androidx.compose.ui.text.style.TextOverflow
import androidx.compose.ui.unit.dp
import com.aliothmoon.maafw.R
import com.aliothmoon.maafw.cooking.CookingInventoryScanSummary
import com.aliothmoon.maafw.cooking.CookingRecipeScanSummary
import com.aliothmoon.maafw.cooking.CookingScanBridge
import com.aliothmoon.maafw.cooking.CookingScanUiSnapshot
import com.aliothmoon.maafw.cooking.CookingScanUnresolvedSlot
import com.aliothmoon.maafw.cooking.RecipeExploreHintItem
import com.aliothmoon.maafw.cooking.RecipeExploreHintSummary
import com.aliothmoon.maafw.ui.components.MaaButton
import com.aliothmoon.maafw.ui.components.MaaOutlinedButton
import kotlinx.serialization.json.JsonArray
import kotlinx.serialization.json.JsonPrimitive
import kotlinx.serialization.json.buildJsonObject
import kotlinx.serialization.json.put

/** 独立菜谱探索（`PetitRecipeExplore`）4 模式枚举，与 C++ `RecipeExploreMode` 1:1 对齐。 */
enum class RecipeExploreUiMode(val wireValue: String) {
    HINT("hint"),
    CURRENT("current"),
    PENDING("pending"),
    CATALOG("catalog"),
}

/** 探索食材品质上限枚举，与 C++ `CookMaxQuality` 1:1 对齐（严禁炫彩/未知）。 */
enum class RecipeExploreQualityCap(val wireValue: String) {
    WHITE("white"),
    BLUE("blue"),
    PURPLE("purple"),
    GOLD("gold"),
    ;

    val supportsRareConfirm: Boolean
        get() = this == PURPLE || this == GOLD
}

/** 独立菜谱探索启动配置快照，可直接序列化为 C++ `PetitRecipeExplore` `custom_action_param`。 */
data class RecipeExploreLaunchConfig(
    val mode: RecipeExploreUiMode = RecipeExploreUiMode.HINT,
    val maxQuality: RecipeExploreQualityCap = RecipeExploreQualityCap.BLUE,
    val reserve: Int = 1,
    val maxRuns: Int = 5,
    val confirmRare: Boolean = false,
    val rescan: Boolean = false,
    val excludedItems: Set<String> = emptySet(),
    val crabGuardEnabled: Boolean = true,
) {
    val sanitizedReserve: Int
        get() = reserve.coerceIn(0, 999)

    val effectiveMaxRuns: Int
        get() = if (mode == RecipeExploreUiMode.CURRENT) 1 else maxRuns.coerceIn(1, 100)

    /** 仅在非 hint 模式且品质上限达到紫/金时允许开启自动确认高品质弹窗。 */
    val effectiveConfirmRare: Boolean
        get() = confirmRare && mode != RecipeExploreUiMode.HINT && maxQuality.supportsRareConfirm

    /** 序列化为 C++ `RecipeExploreConfig::from_json` 标准参数 JSON（含禁用清单与螃蟹护栏）。 */
    fun toActionParamJson(): String = buildJsonObject {
        put("mode", mode.wireValue)
        put("max_quality", maxQuality.wireValue)
        put("reserve", sanitizedReserve)
        put("max_runs", effectiveMaxRuns)
        put("confirm_rare", effectiveConfirmRare)
        put("one_dish", mode == RecipeExploreUiMode.CURRENT)
        put("rescan", rescan && (mode == RecipeExploreUiMode.PENDING || mode == RecipeExploreUiMode.CATALOG))
        put("crab_guard_enabled", crabGuardEnabled)
        put(
            "excluded_items",
            JsonArray(
                excludedItems.asSequence()
                    .map(String::trim)
                    .filter(String::isNotEmpty)
                    .distinct()
                    .map(::JsonPrimitive)
                    .toList(),
            ),
        )
    }.toString()
}

/**
 * 可直接嵌入 `RecipeWorkbenchScreen` 的「扫描与自动探索」面板组件：
 * - 一键触发只读「扫描料理库存」(`PetitCookingInventoryScan`) 与「扫描料理菜谱」(`PetitCookingRecipeScan`)；
 * - 实时展示最近扫描摘要、未识别槽位明细与 `recipe_explore_hint` 零消耗配方提示；
 * - 提供 `PetitRecipeExplore` 4 模式（hint / current / pending / catalog）配置与安全护栏启动回调。
 */
@OptIn(ExperimentalLayoutApi::class)
@Composable
fun CookingExplorePanel(
    onTriggerInventoryScan: () -> Unit,
    onTriggerRecipeScan: () -> Unit,
    onStartRecipeExplore: (RecipeExploreLaunchConfig) -> Unit,
    modifier: Modifier = Modifier,
    scanSnapshot: CookingScanUiSnapshot? = null,
    isTaskRunning: Boolean = false,
    initialConfig: RecipeExploreLaunchConfig = RecipeExploreLaunchConfig(),
    onStopRunningTask: (() -> Unit)? = null,
    onConfigChanged: ((RecipeExploreLaunchConfig) -> Unit)? = null,
    scrollable: Boolean = true,
) {
    val bridgeSnapshot by CookingScanBridge.snapshot.collectAsState()
    val activeSnapshot = scanSnapshot ?: bridgeSnapshot
    var config by remember(initialConfig) { mutableStateOf(initialConfig) }

    fun updateConfig(next: RecipeExploreLaunchConfig) {
        val normalized = next.copy(
            reserve = next.reserve.coerceIn(0, 999),
            maxRuns = next.maxRuns.coerceIn(1, 100),
            confirmRare = if (next.maxQuality.supportsRareConfirm && next.mode != RecipeExploreUiMode.HINT) {
                next.confirmRare
            } else {
                false
            },
        )
        config = normalized
        onConfigChanged?.invoke(normalized)
    }

    val containerModifier = if (scrollable) {
        modifier
            .fillMaxWidth()
            .verticalScroll(rememberScrollState())
            .padding(horizontal = 12.dp, vertical = 10.dp)
    } else {
        modifier
            .fillMaxWidth()
            .padding(horizontal = 12.dp, vertical = 10.dp)
    }

    Column(
        modifier = containerModifier,
        verticalArrangement = Arrangement.spacedBy(12.dp),
    ) {
        // 1. 一键只读扫描卡片（料理库存 + 料理菜谱）
        ScanActionsSectionCard(
            inventoryScan = activeSnapshot.latestInventoryScan,
            recipeScan = activeSnapshot.latestRecipeScan,
            isTaskRunning = isTaskRunning,
            onTriggerInventoryScan = onTriggerInventoryScan,
            onTriggerRecipeScan = onTriggerRecipeScan,
            onStopRunningTask = onStopRunningTask,
        )

        // 2. 未识别槽位与扫描异常提醒
        if (activeSnapshot.unresolvedSlots.isNotEmpty()) {
            UnresolvedSlotsSectionCard(unresolvedSlots = activeSnapshot.unresolvedSlots)
        }

        // 3. 独立菜谱探索 4 模式配置与启动卡
        RecipeExploreConfigCard(
            config = config,
            isTaskRunning = isTaskRunning,
            onConfigChange = ::updateConfig,
            onStartExplore = { onStartRecipeExplore(config) },
            onStopRunningTask = onStopRunningTask,
        )

        // 4. 最近配方提示结果卡（hint 零消耗提示）
        activeSnapshot.latestExploreHints?.let { hintSummary ->
            ExploreHintsSectionCard(hintSummary = hintSummary)
        }
    }
}

@OptIn(ExperimentalLayoutApi::class)
@Composable
private fun ScanActionsSectionCard(
    inventoryScan: CookingInventoryScanSummary?,
    recipeScan: CookingRecipeScanSummary?,
    isTaskRunning: Boolean,
    onTriggerInventoryScan: () -> Unit,
    onTriggerRecipeScan: () -> Unit,
    onStopRunningTask: (() -> Unit)?,
) {
    val scheme = MaterialTheme.colorScheme
    ExplorePanelCard(
        title = stringResource(R.string.cook_scan_section_scan_title),
        leadingIcon = {
            Icon(
                imageVector = Icons.Outlined.Inventory2,
                contentDescription = null,
                tint = scheme.primary,
                modifier = Modifier.size(18.dp),
            )
        },
    ) {
        Text(
            text = stringResource(R.string.cook_scan_section_scan_desc),
            style = MaterialTheme.typography.bodySmall,
            color = scheme.onSurfaceVariant,
        )

        FlowRow(
            modifier = Modifier.fillMaxWidth(),
            horizontalArrangement = Arrangement.spacedBy(8.dp),
            verticalArrangement = Arrangement.spacedBy(8.dp),
        ) {
            FilledTonalButton(
                onClick = onTriggerInventoryScan,
                enabled = !isTaskRunning,
                contentPadding = PaddingValues(horizontal = 14.dp, vertical = 8.dp),
            ) {
                Icon(
                    imageVector = Icons.Outlined.Inventory2,
                    contentDescription = null,
                    modifier = Modifier.size(16.dp),
                )
                Spacer(Modifier.width(6.dp))
                Text(stringResource(R.string.cook_scan_btn_inventory))
            }

            FilledTonalButton(
                onClick = onTriggerRecipeScan,
                enabled = !isTaskRunning,
                contentPadding = PaddingValues(horizontal = 14.dp, vertical = 8.dp),
            ) {
                Icon(
                    imageVector = Icons.Outlined.MenuBook,
                    contentDescription = null,
                    modifier = Modifier.size(16.dp),
                )
                Spacer(Modifier.width(6.dp))
                Text(stringResource(R.string.cook_scan_btn_recipes))
            }

            if (isTaskRunning && onStopRunningTask != null) {
                MaaOutlinedButton(onClick = onStopRunningTask) {
                    Icon(
                        imageVector = Icons.Outlined.Stop,
                        contentDescription = null,
                        tint = scheme.error,
                        modifier = Modifier.size(16.dp),
                    )
                    Spacer(Modifier.width(4.dp))
                    Text(
                        text = stringResource(R.string.cook_scan_btn_stop),
                        color = scheme.error,
                    )
                }
            }
        }

        if (inventoryScan == null && recipeScan == null) {
            Text(
                text = stringResource(R.string.cook_scan_no_summary_yet),
                style = MaterialTheme.typography.labelSmall,
                color = scheme.onSurfaceVariant,
            )
        }

        inventoryScan?.let { inv ->
            Surface(
                modifier = Modifier.fillMaxWidth(),
                shape = RoundedCornerShape(10.dp),
                color = scheme.surfaceContainerHigh,
            ) {
                Column(
                    modifier = Modifier
                        .fillMaxWidth()
                        .padding(horizontal = 10.dp, vertical = 8.dp),
                    verticalArrangement = Arrangement.spacedBy(4.dp),
                ) {
                    Row(
                        modifier = Modifier.fillMaxWidth(),
                        horizontalArrangement = Arrangement.SpaceBetween,
                        verticalAlignment = Alignment.CenterVertically,
                    ) {
                        Text(
                            text = stringResource(
                                R.string.cook_scan_inventory_summary_fmt,
                                inv.itemCount,
                                inv.pagesScanned,
                                inv.unresolved.size,
                            ),
                            style = MaterialTheme.typography.labelMedium.copy(
                                fontWeight = FontWeight.SemiBold,
                                fontFeatureSettings = "tnum",
                            ),
                            modifier = Modifier.weight(1f),
                        )
                        StatusBadgePill(
                            text = stringResource(
                                if (inv.complete) R.string.cook_scan_badge_complete else R.string.cook_scan_badge_partial,
                            ),
                            containerColor = if (inv.complete) scheme.primaryContainer else scheme.tertiaryContainer,
                            contentColor = if (inv.complete) scheme.onPrimaryContainer else scheme.onTertiaryContainer,
                        )
                    }
                    inv.warnings.take(3).forEach { warn ->
                        Text(
                            text = warn,
                            style = MaterialTheme.typography.labelSmall,
                            color = scheme.onSurfaceVariant,
                            maxLines = 2,
                            overflow = TextOverflow.Ellipsis,
                        )
                    }
                }
            }
        }

        recipeScan?.let { rec ->
            Surface(
                modifier = Modifier.fillMaxWidth(),
                shape = RoundedCornerShape(10.dp),
                color = scheme.surfaceContainerHigh,
            ) {
                Column(
                    modifier = Modifier
                        .fillMaxWidth()
                        .padding(horizontal = 10.dp, vertical = 8.dp),
                    verticalArrangement = Arrangement.spacedBy(4.dp),
                ) {
                    Row(
                        modifier = Modifier.fillMaxWidth(),
                        horizontalArrangement = Arrangement.SpaceBetween,
                        verticalAlignment = Alignment.CenterVertically,
                    ) {
                        Text(
                            text = stringResource(
                                R.string.cook_scan_recipe_summary_fmt,
                                rec.unlockedCount,
                                rec.masteredCount,
                                rec.pendingCount,
                                rec.lockedCount,
                            ),
                            style = MaterialTheme.typography.labelMedium.copy(
                                fontWeight = FontWeight.SemiBold,
                                fontFeatureSettings = "tnum",
                            ),
                            modifier = Modifier.weight(1f),
                        )
                        rec.cookingLevel?.let { lvl ->
                            StatusBadgePill(
                                text = stringResource(R.string.cook_scan_level_badge_fmt, lvl),
                                containerColor = scheme.secondaryContainer,
                                contentColor = scheme.onSecondaryContainer,
                            )
                        }
                    }
                    rec.notes.take(3).forEach { note ->
                        Text(
                            text = note,
                            style = MaterialTheme.typography.labelSmall,
                            color = scheme.onSurfaceVariant,
                            maxLines = 2,
                            overflow = TextOverflow.Ellipsis,
                        )
                    }
                }
            }
        }
    }
}

@OptIn(ExperimentalLayoutApi::class)
@Composable
private fun UnresolvedSlotsSectionCard(
    unresolvedSlots: List<CookingScanUnresolvedSlot>,
) {
    val scheme = MaterialTheme.colorScheme
    ExplorePanelCard(
        title = stringResource(R.string.cook_scan_unresolved_title_fmt, unresolvedSlots.size),
        leadingIcon = {
            Icon(
                imageVector = Icons.Outlined.WarningAmber,
                contentDescription = null,
                tint = scheme.error,
                modifier = Modifier.size(18.dp),
            )
        },
    ) {
        Text(
            text = stringResource(R.string.cook_scan_unresolved_desc),
            style = MaterialTheme.typography.bodySmall,
            color = scheme.onSurfaceVariant,
        )
        FlowRow(
            modifier = Modifier.fillMaxWidth(),
            horizontalArrangement = Arrangement.spacedBy(6.dp),
            verticalArrangement = Arrangement.spacedBy(6.dp),
        ) {
            unresolvedSlots.take(24).forEach { slot ->
                val primary = slot.name.ifBlank {
                    slot.materialId.ifBlank {
                        stringResource(R.string.cook_scan_slot_pos_fmt, slot.row + 1, slot.col + 1)
                    }
                }
                val reasonLabel = stringResource(unresolvedReasonRes(slot.reason))
                val chipText = when {
                    slot.stars in 1..3 && slot.count != null -> stringResource(
                        R.string.cook_scan_unresolved_chip_star_cnt_fmt,
                        primary,
                        slot.stars,
                        slot.count,
                        reasonLabel,
                    )
                    slot.count != null -> stringResource(
                        R.string.cook_scan_unresolved_chip_cnt_fmt,
                        primary,
                        slot.count,
                        reasonLabel,
                    )
                    else -> stringResource(
                        R.string.cook_scan_unresolved_chip_basic_fmt,
                        primary,
                        reasonLabel,
                    )
                }
                Surface(
                    shape = RoundedCornerShape(8.dp),
                    color = scheme.errorContainer.copy(alpha = 0.55f),
                    border = BorderStroke(1.dp, scheme.error.copy(alpha = 0.35f)),
                ) {
                    Text(
                        text = chipText,
                        style = MaterialTheme.typography.labelSmall.copy(fontFeatureSettings = "tnum"),
                        color = scheme.onErrorContainer,
                        maxLines = 1,
                        overflow = TextOverflow.Ellipsis,
                        modifier = Modifier.padding(horizontal = 8.dp, vertical = 4.dp),
                    )
                }
            }
        }
    }
}

@OptIn(ExperimentalLayoutApi::class)
@Composable
private fun RecipeExploreConfigCard(
    config: RecipeExploreLaunchConfig,
    isTaskRunning: Boolean,
    onConfigChange: (RecipeExploreLaunchConfig) -> Unit,
    onStartExplore: () -> Unit,
    onStopRunningTask: (() -> Unit)?,
) {
    val scheme = MaterialTheme.colorScheme
    ExplorePanelCard(
        title = stringResource(R.string.cook_scan_explore_title),
        leadingIcon = {
            Icon(
                imageVector = Icons.Outlined.Explore,
                contentDescription = null,
                tint = scheme.primary,
                modifier = Modifier.size(18.dp),
            )
        },
    ) {
        // 模式选择（4 模式）
        Text(
            text = stringResource(R.string.cook_scan_explore_mode_label),
            style = MaterialTheme.typography.labelMedium,
            fontWeight = FontWeight.SemiBold,
        )
        FlowRow(
            modifier = Modifier.fillMaxWidth(),
            horizontalArrangement = Arrangement.spacedBy(6.dp),
            verticalArrangement = Arrangement.spacedBy(6.dp),
        ) {
            RecipeExploreUiMode.entries.forEach { mode ->
                FilterChip(
                    selected = config.mode == mode,
                    onClick = { onConfigChange(config.copy(mode = mode)) },
                    label = { Text(stringResource(exploreModeLabelRes(mode))) },
                    leadingIcon = if (config.mode == mode) {
                        {
                            Icon(
                                imageVector = Icons.Outlined.Check,
                                contentDescription = null,
                                modifier = Modifier.size(15.dp),
                            )
                        }
                    } else {
                        null
                    },
                )
            }
        }
        Text(
            text = stringResource(exploreModeDescRes(config.mode)),
            style = MaterialTheme.typography.bodySmall,
            color = if (config.mode == RecipeExploreUiMode.HINT) scheme.primary else scheme.onSurfaceVariant,
        )

        HorizontalDivider(color = scheme.outlineVariant.copy(alpha = 0.5f))

        // 品质上限选择
        Text(
            text = stringResource(R.string.cook_scan_explore_quality_label),
            style = MaterialTheme.typography.labelMedium,
            fontWeight = FontWeight.SemiBold,
        )
        FlowRow(
            modifier = Modifier.fillMaxWidth(),
            horizontalArrangement = Arrangement.spacedBy(6.dp),
            verticalArrangement = Arrangement.spacedBy(6.dp),
        ) {
            RecipeExploreQualityCap.entries.forEach { cap ->
                FilterChip(
                    selected = config.maxQuality == cap,
                    onClick = { onConfigChange(config.copy(maxQuality = cap)) },
                    label = { Text(stringResource(qualityCapLabelRes(cap))) },
                )
            }
        }

        // 炫彩与未知品质硬保护提示条
        Surface(
            modifier = Modifier.fillMaxWidth(),
            shape = RoundedCornerShape(8.dp),
            color = scheme.secondaryContainer.copy(alpha = 0.55f),
        ) {
            Row(
                modifier = Modifier
                    .fillMaxWidth()
                    .padding(horizontal = 10.dp, vertical = 6.dp),
                verticalAlignment = Alignment.CenterVertically,
                horizontalArrangement = Arrangement.spacedBy(6.dp),
            ) {
                Icon(
                    imageVector = Icons.Outlined.Shield,
                    contentDescription = null,
                    tint = scheme.primary,
                    modifier = Modifier.size(16.dp),
                )
                Text(
                    text = stringResource(R.string.cook_scan_explore_radiant_guard_notice),
                    style = MaterialTheme.typography.labelSmall,
                    color = scheme.onSecondaryContainer,
                )
            }
        }

        // 保留数量与单次探索上限步进器
        Row(
            modifier = Modifier.fillMaxWidth(),
            horizontalArrangement = Arrangement.SpaceBetween,
            verticalAlignment = Alignment.CenterVertically,
        ) {
            Column(modifier = Modifier.weight(1f)) {
                Text(
                    text = stringResource(R.string.cook_scan_explore_reserve_label),
                    style = MaterialTheme.typography.bodyMedium,
                    fontWeight = FontWeight.Medium,
                )
                Text(
                    text = stringResource(R.string.cook_scan_explore_reserve_desc),
                    style = MaterialTheme.typography.labelSmall,
                    color = scheme.onSurfaceVariant,
                )
            }
            ExploreIntStepper(
                value = config.sanitizedReserve,
                minValue = 0,
                maxValue = 999,
                enabled = !isTaskRunning,
                onChange = { next -> onConfigChange(config.copy(reserve = next)) },
            )
        }

        Row(
            modifier = Modifier.fillMaxWidth(),
            horizontalArrangement = Arrangement.SpaceBetween,
            verticalAlignment = Alignment.CenterVertically,
        ) {
            Column(modifier = Modifier.weight(1f)) {
                Text(
                    text = stringResource(R.string.cook_scan_explore_max_runs_label),
                    style = MaterialTheme.typography.bodyMedium,
                    fontWeight = FontWeight.Medium,
                )
                Text(
                    text = stringResource(R.string.cook_scan_explore_max_runs_desc),
                    style = MaterialTheme.typography.labelSmall,
                    color = scheme.onSurfaceVariant,
                )
            }
            ExploreIntStepper(
                value = config.effectiveMaxRuns,
                minValue = 1,
                maxValue = 100,
                enabled = !isTaskRunning && config.mode != RecipeExploreUiMode.CURRENT,
                onChange = { next -> onConfigChange(config.copy(maxRuns = next)) },
            )
        }

        // 高品质弹窗自动确认开关（炫彩弹窗永不放行）
        val confirmRareEnabled = !isTaskRunning &&
            config.mode != RecipeExploreUiMode.HINT &&
            config.maxQuality.supportsRareConfirm
        Row(
            modifier = Modifier.fillMaxWidth(),
            verticalAlignment = Alignment.CenterVertically,
            horizontalArrangement = Arrangement.spacedBy(10.dp),
        ) {
            Column(modifier = Modifier.weight(1f)) {
                Text(
                    text = stringResource(R.string.cook_scan_explore_confirm_rare_label),
                    style = MaterialTheme.typography.bodyMedium,
                    fontWeight = FontWeight.Medium,
                )
                Text(
                    text = stringResource(R.string.cook_scan_explore_confirm_rare_desc),
                    style = MaterialTheme.typography.labelSmall,
                    color = scheme.onSurfaceVariant,
                )
            }
            Switch(
                checked = config.effectiveConfirmRare,
                onCheckedChange = { checked -> onConfigChange(config.copy(confirmRare = checked)) },
                enabled = confirmRareEnabled,
            )
        }

        if (config.mode == RecipeExploreUiMode.PENDING || config.mode == RecipeExploreUiMode.CATALOG) {
            Row(
                modifier = Modifier.fillMaxWidth(),
                verticalAlignment = Alignment.CenterVertically,
                horizontalArrangement = Arrangement.spacedBy(10.dp),
            ) {
                Column(modifier = Modifier.weight(1f)) {
                    Text(
                        text = stringResource(R.string.cook_scan_explore_rescan_label),
                        style = MaterialTheme.typography.bodyMedium,
                        fontWeight = FontWeight.Medium,
                    )
                    Text(
                        text = stringResource(R.string.cook_scan_explore_rescan_desc),
                        style = MaterialTheme.typography.labelSmall,
                        color = scheme.onSurfaceVariant,
                    )
                }
                Switch(
                    checked = config.rescan,
                    onCheckedChange = { checked -> onConfigChange(config.copy(rescan = checked)) },
                    enabled = !isTaskRunning,
                )
            }
        }

        Row(
            modifier = Modifier.fillMaxWidth(),
            horizontalArrangement = Arrangement.spacedBy(8.dp),
            verticalAlignment = Alignment.CenterVertically,
        ) {
            MaaButton(
                onClick = onStartExplore,
                enabled = !isTaskRunning,
                modifier = Modifier.weight(1f),
            ) {
                Icon(
                    imageVector = if (config.mode == RecipeExploreUiMode.HINT) {
                        Icons.Outlined.Lightbulb
                    } else {
                        Icons.Outlined.PlayArrow
                    },
                    contentDescription = null,
                    modifier = Modifier.size(18.dp),
                )
                Spacer(Modifier.width(6.dp))
                Text(
                    text = stringResource(
                        if (config.mode == RecipeExploreUiMode.HINT) {
                            R.string.cook_scan_explore_start_hint
                        } else {
                            R.string.cook_scan_explore_start_run
                        },
                    ),
                )
            }
            if (isTaskRunning && onStopRunningTask != null) {
                MaaOutlinedButton(onClick = onStopRunningTask) {
                    Text(
                        text = stringResource(R.string.cook_scan_btn_stop),
                        color = scheme.error,
                    )
                }
            }
        }
    }
}

@OptIn(ExperimentalLayoutApi::class)
@Composable
private fun ExploreHintsSectionCard(
    hintSummary: RecipeExploreHintSummary,
) {
    val scheme = MaterialTheme.colorScheme
    ExplorePanelCard(
        title = stringResource(R.string.cook_scan_hints_title_fmt, hintSummary.hints.size),
        leadingIcon = {
            Icon(
                imageVector = Icons.Outlined.AutoAwesome,
                contentDescription = null,
                tint = scheme.primary,
                modifier = Modifier.size(18.dp),
            )
        },
    ) {
        if (hintSummary.zeroConsumption) {
            StatusBadgePill(
                text = stringResource(R.string.cook_scan_hints_zero_cost_badge),
                containerColor = scheme.primaryContainer,
                contentColor = scheme.onPrimaryContainer,
            )
        }
        if (hintSummary.hints.isEmpty()) {
            Text(
                text = stringResource(R.string.cook_scan_hints_empty),
                style = MaterialTheme.typography.bodySmall,
                color = scheme.onSurfaceVariant,
            )
        } else {
            Column(verticalArrangement = Arrangement.spacedBy(8.dp)) {
                hintSummary.hints.forEach { hint ->
                    ExploreHintItemRow(hint = hint)
                }
            }
        }
    }
}

@OptIn(ExperimentalLayoutApi::class)
@Composable
private fun ExploreHintItemRow(
    hint: RecipeExploreHintItem,
) {
    val scheme = MaterialTheme.colorScheme
    Surface(
        modifier = Modifier.fillMaxWidth(),
        shape = RoundedCornerShape(10.dp),
        color = scheme.surfaceContainerHigh,
        border = BorderStroke(1.dp, scheme.outlineVariant),
    ) {
        Column(
            modifier = Modifier
                .fillMaxWidth()
                .padding(horizontal = 10.dp, vertical = 8.dp),
            verticalArrangement = Arrangement.spacedBy(4.dp),
        ) {
            Row(
                modifier = Modifier.fillMaxWidth(),
                horizontalArrangement = Arrangement.SpaceBetween,
                verticalAlignment = Alignment.CenterVertically,
            ) {
                Text(
                    text = hint.recipeName,
                    style = MaterialTheme.typography.titleSmall,
                    fontWeight = FontWeight.SemiBold,
                    maxLines = 1,
                    overflow = TextOverflow.Ellipsis,
                    modifier = Modifier.weight(1f),
                )
                StatusBadgePill(
                    text = stringResource(
                        if (hint.explorable) R.string.cook_scan_hint_explorable else R.string.cook_scan_hint_blocked,
                    ),
                    containerColor = if (hint.explorable) scheme.primaryContainer else scheme.errorContainer,
                    contentColor = if (hint.explorable) scheme.onPrimaryContainer else scheme.onErrorContainer,
                )
            }
            if (hint.recommendedSlots.isNotEmpty()) {
                FlowRow(
                    horizontalArrangement = Arrangement.spacedBy(6.dp),
                    verticalArrangement = Arrangement.spacedBy(4.dp),
                ) {
                    hint.recommendedSlots.forEach { slot ->
                        StatusBadgePill(
                            text = slot,
                            containerColor = scheme.surfaceContainerHighest,
                            contentColor = scheme.onSurface,
                        )
                    }
                }
            }
            if (hint.note.isNotBlank()) {
                Text(
                    text = hint.note,
                    style = MaterialTheme.typography.labelSmall,
                    color = scheme.onSurfaceVariant,
                )
            }
        }
    }
}

@Composable
private fun ExplorePanelCard(
    title: String,
    leadingIcon: @Composable () -> Unit,
    content: @Composable () -> Unit,
) {
    Card(
        modifier = Modifier.fillMaxWidth(),
        shape = RoundedCornerShape(14.dp),
        colors = CardDefaults.cardColors(containerColor = MaterialTheme.colorScheme.surfaceContainerLow),
        border = BorderStroke(1.dp, MaterialTheme.colorScheme.outlineVariant),
    ) {
        Column(
            modifier = Modifier
                .fillMaxWidth()
                .padding(12.dp),
            verticalArrangement = Arrangement.spacedBy(8.dp),
        ) {
            Row(
                verticalAlignment = Alignment.CenterVertically,
                horizontalArrangement = Arrangement.spacedBy(6.dp),
            ) {
                leadingIcon()
                Text(
                    text = title,
                    style = MaterialTheme.typography.titleSmall,
                    fontWeight = FontWeight.SemiBold,
                )
            }
            content()
        }
    }
}

@Composable
private fun StatusBadgePill(
    text: String,
    containerColor: Color,
    contentColor: Color,
) {
    Surface(
        shape = RoundedCornerShape(999.dp),
        color = containerColor,
    ) {
        Text(
            text = text,
            style = MaterialTheme.typography.labelSmall.copy(
                fontWeight = FontWeight.Medium,
                fontFeatureSettings = "tnum",
            ),
            color = contentColor,
            maxLines = 1,
            overflow = TextOverflow.Ellipsis,
            modifier = Modifier.padding(horizontal = 8.dp, vertical = 3.dp),
        )
    }
}

@Composable
private fun ExploreIntStepper(
    value: Int,
    minValue: Int,
    maxValue: Int,
    enabled: Boolean,
    onChange: (Int) -> Unit,
) {
    Surface(
        shape = RoundedCornerShape(8.dp),
        color = MaterialTheme.colorScheme.surfaceContainerHigh,
    ) {
        Row(
            verticalAlignment = Alignment.CenterVertically,
            modifier = Modifier.padding(horizontal = 4.dp, vertical = 2.dp),
        ) {
            IconButton(
                onClick = { if (value > minValue) onChange(value - 1) },
                enabled = enabled && value > minValue,
                modifier = Modifier.size(28.dp),
            ) {
                Icon(
                    imageVector = Icons.Outlined.Remove,
                    contentDescription = stringResource(R.string.cook_scan_stepper_dec),
                    modifier = Modifier.size(14.dp),
                )
            }
            Spacer(Modifier.width(4.dp))
            Text(
                text = value.toString(),
                style = MaterialTheme.typography.labelMedium.copy(fontFeatureSettings = "tnum"),
                maxLines = 1,
            )
            Spacer(Modifier.width(4.dp))
            IconButton(
                onClick = { if (value < maxValue) onChange(value + 1) },
                enabled = enabled && value < maxValue,
                modifier = Modifier.size(28.dp),
            ) {
                Icon(
                    imageVector = Icons.Outlined.Add,
                    contentDescription = stringResource(R.string.cook_scan_stepper_inc),
                    modifier = Modifier.size(14.dp),
                )
            }
        }
    }
}

@StringRes
private fun exploreModeLabelRes(mode: RecipeExploreUiMode): Int = when (mode) {
    RecipeExploreUiMode.HINT -> R.string.cook_scan_mode_hint
    RecipeExploreUiMode.CURRENT -> R.string.cook_scan_mode_current
    RecipeExploreUiMode.PENDING -> R.string.cook_scan_mode_pending
    RecipeExploreUiMode.CATALOG -> R.string.cook_scan_mode_catalog
}

@StringRes
private fun exploreModeDescRes(mode: RecipeExploreUiMode): Int = when (mode) {
    RecipeExploreUiMode.HINT -> R.string.cook_scan_mode_hint_desc
    RecipeExploreUiMode.CURRENT -> R.string.cook_scan_mode_current_desc
    RecipeExploreUiMode.PENDING -> R.string.cook_scan_mode_pending_desc
    RecipeExploreUiMode.CATALOG -> R.string.cook_scan_mode_catalog_desc
}

@StringRes
private fun qualityCapLabelRes(cap: RecipeExploreQualityCap): Int = when (cap) {
    RecipeExploreQualityCap.WHITE -> R.string.cook_scan_quality_white
    RecipeExploreQualityCap.BLUE -> R.string.cook_scan_quality_blue
    RecipeExploreQualityCap.PURPLE -> R.string.cook_scan_quality_purple
    RecipeExploreQualityCap.GOLD -> R.string.cook_scan_quality_gold
}

@StringRes
private fun unresolvedReasonRes(reason: String): Int = when (reason.trim()) {
    "icon_unrecognized" -> R.string.cook_scan_reason_icon
    "count_unreadable" -> R.string.cook_scan_reason_count
    "conflict" -> R.string.cook_scan_reason_conflict
    "star_unverified" -> R.string.cook_scan_reason_star
    "gap" -> R.string.cook_scan_reason_gap
    "unknown_material_id" -> R.string.cook_scan_reason_unknown_id
    else -> R.string.cook_scan_reason_generic
}
