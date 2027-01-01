package com.aliothmoon.maafw.ui.compost

import androidx.annotation.StringRes
import androidx.compose.foundation.BorderStroke
import androidx.compose.foundation.clickable
import androidx.compose.foundation.layout.Arrangement
import androidx.compose.foundation.layout.Column
import androidx.compose.foundation.layout.ExperimentalLayoutApi
import androidx.compose.foundation.layout.FlowRow
import androidx.compose.foundation.layout.Row
import androidx.compose.foundation.layout.Spacer
import androidx.compose.foundation.layout.fillMaxWidth
import androidx.compose.foundation.layout.height
import androidx.compose.foundation.layout.padding
import androidx.compose.foundation.layout.size
import androidx.compose.foundation.shape.RoundedCornerShape
import androidx.compose.material.icons.Icons
import androidx.compose.material.icons.outlined.Add
import androidx.compose.material.icons.outlined.Check
import androidx.compose.material.icons.outlined.CheckCircle
import androidx.compose.material.icons.outlined.Info
import androidx.compose.material.icons.outlined.Remove
import androidx.compose.material.icons.outlined.Schedule
import androidx.compose.material.icons.outlined.WarningAmber
import androidx.compose.material3.HorizontalDivider
import androidx.compose.material3.Icon
import androidx.compose.material3.IconButton
import androidx.compose.material3.LinearProgressIndicator
import androidx.compose.material3.MaterialTheme
import androidx.compose.material3.Surface
import androidx.compose.material3.Text
import androidx.compose.material3.TextButton
import androidx.compose.runtime.Composable
import androidx.compose.runtime.getValue
import androidx.compose.runtime.mutableIntStateOf
import androidx.compose.runtime.mutableStateOf
import androidx.compose.runtime.remember
import androidx.compose.runtime.saveable.rememberSaveable
import androidx.compose.runtime.setValue
import androidx.compose.ui.Alignment
import androidx.compose.ui.Modifier
import androidx.compose.ui.draw.clip
import androidx.compose.ui.res.stringResource
import androidx.compose.ui.text.font.FontWeight
import androidx.compose.ui.text.style.TextOverflow
import androidx.compose.ui.unit.dp
import com.aliothmoon.maafw.R
import com.aliothmoon.maafw.compost.DeadlineDay
import com.aliothmoon.maafw.compost.FertilizerBlendEvaluation
import com.aliothmoon.maafw.compost.FertilizerComboKey
import com.aliothmoon.maafw.compost.FertilizerId
import com.aliothmoon.maafw.compost.FertilizerInputItem
import com.aliothmoon.maafw.compost.FertilizerMaterialDef
import com.aliothmoon.maafw.compost.FertilizerPlannerEngine
import com.aliothmoon.maafw.compost.MaterialRank
import com.aliothmoon.maafw.compost.RecommendedFertilizerCombo
import com.aliothmoon.maafw.theme.MaaDesignTokens
import com.aliothmoon.maafw.theme.MaaTheme
import com.aliothmoon.maafw.ui.components.MaaButton
import com.aliothmoon.maafw.ui.components.MaaCard
import com.aliothmoon.maafw.ui.components.MaaChoiceChip
import com.aliothmoon.maafw.ui.components.MaaOutlinedButton
import com.aliothmoon.maafw.ui.components.MaaTimePickerDialog
import com.aliothmoon.maafw.ui.components.MaaToneBadge
import java.time.Instant
import java.time.LocalDateTime
import java.time.LocalTime
import java.time.ZoneId
import kotlin.math.roundToInt

private enum class PlannerSubMode {
    WIZARD,
    CALCULATOR,
}

private data class DeadlineQuickPreset(
    val clock: String,
    val display: String,
    val day: DeadlineDay?,
    @param:StringRes val labelRes: Int,
)

private val QUICK_PRESETS = listOf(
    DeadlineQuickPreset("12:00", "12:00", null, R.string.compost_deadline_preset_noon),
    DeadlineQuickPreset("00:00", "24:00", null, R.string.compost_deadline_preset_midnight),
    DeadlineQuickPreset("08:00", "08:00", DeadlineDay.TOMORROW, R.string.compost_deadline_preset_morning),
    DeadlineQuickPreset("16:30", "16:30", null, R.string.compost_deadline_preset_afternoon),
)

private val OFFSET_DELTAS = listOf(
    "-1h" to -60,
    "+30m" to 30,
    "+1h" to 60,
    "+4h" to 240,
)

/**
 * 堆肥桶 N-P-K 配肥向导与截止时间倒推规划面板（语义对齐上游 PR #1916）。
 */
@OptIn(ExperimentalLayoutApi::class)
@Composable
fun FertilizerPlannerHost(
    nowMs: Long,
    onStartTimer: (bags: Int, label: String) -> Unit,
    modifier: Modifier = Modifier,
) {
    val now = remember(nowMs / 60_000L) {
        if (nowMs > 0L) {
            Instant.ofEpochMilli(nowMs).atZone(ZoneId.systemDefault()).toLocalDateTime()
        } else {
            LocalDateTime.now()
        }
    }

    var subMode by rememberSaveable { mutableStateOf(PlannerSubMode.WIZARD) }
    var plantingLevel by rememberSaveable { mutableIntStateOf(8) }
    var targetFertilizer by rememberSaveable { mutableStateOf(FertilizerId.SUPERIOR) }
    var targetBags by rememberSaveable { mutableIntStateOf(25) }
    var deadline by remember {
        mutableStateOf(FertilizerPlannerEngine.deadlineAt(now, "23:30") ?: now.plusHours(4))
    }
    var blendInputs by remember {
        mutableStateOf(
            FertilizerPlannerEngine.recommendFertilizerCombos(8, FertilizerId.SUPERIOR, 25)
                .firstOrNull()
                ?.items
                .orEmpty(),
        )
    }

    val tiers = remember(plantingLevel) {
        FertilizerPlannerEngine.getFertilizerTiersForLevel(plantingLevel)
            .filter(FertilizerPlannerEngine::isDeadlineTier)
    }
    val effectiveTargetBags = remember(tiers, targetBags) {
        if (tiers.any { it.bags == targetBags }) targetBags else tiers.last().bags
    }

    Column(
        modifier = modifier.fillMaxWidth(),
        verticalArrangement = Arrangement.spacedBy(MaaDesignTokens.Spacing.md),
    ) {
        FlowRow(
            horizontalArrangement = Arrangement.spacedBy(MaaDesignTokens.Spacing.xs),
            verticalArrangement = Arrangement.spacedBy(MaaDesignTokens.Spacing.xs),
        ) {
            MaaChoiceChip(
                label = stringResource(R.string.compost_planner_mode_wizard),
                selected = subMode == PlannerSubMode.WIZARD,
                onClick = { subMode = PlannerSubMode.WIZARD },
            )
            MaaChoiceChip(
                label = stringResource(R.string.compost_planner_mode_calc),
                selected = subMode == PlannerSubMode.CALCULATOR,
                onClick = { subMode = PlannerSubMode.CALCULATOR },
            )
        }

        if (subMode == PlannerSubMode.WIZARD) {
            FertilizerWizardSection(
                plantingLevel = plantingLevel,
                onLevelChange = { plantingLevel = it },
                targetFertilizer = targetFertilizer,
                onTargetFertilizerChange = { targetFertilizer = it },
                now = now,
                deadline = deadline,
                onDeadlineChange = { deadline = it },
                onApplyToCalculator = { items, bags ->
                    targetBags = bags
                    blendInputs = items
                    subMode = PlannerSubMode.CALCULATOR
                },
                onStartTimer = onStartTimer,
            )
        } else {
            FertilizerCalculatorSection(
                plantingLevel = plantingLevel,
                onLevelChange = { plantingLevel = it },
                targetFertilizer = targetFertilizer,
                onTargetFertilizerChange = { targetFertilizer = it },
                targetBags = effectiveTargetBags,
                onTargetBagsChange = { targetBags = it },
                blendInputs = blendInputs,
                onBlendInputsChange = { blendInputs = it },
                now = now,
                deadline = deadline,
                onDeadlineChange = { deadline = it },
                onStartTimer = onStartTimer,
            )
        }
    }
}

@OptIn(ExperimentalLayoutApi::class)
@Composable
private fun FertilizerWizardSection(
    plantingLevel: Int,
    onLevelChange: (Int) -> Unit,
    targetFertilizer: FertilizerId,
    onTargetFertilizerChange: (FertilizerId) -> Unit,
    now: LocalDateTime,
    deadline: LocalDateTime,
    onDeadlineChange: (LocalDateTime) -> Unit,
    onApplyToCalculator: (List<FertilizerInputItem>, Int) -> Unit,
    onStartTimer: (bags: Int, label: String) -> Unit,
) {
    var step by rememberSaveable { mutableIntStateOf(1) }
    var wizardBags by rememberSaveable { mutableStateOf<Int?>(null) }
    var selectedComboId by rememberSaveable { mutableStateOf<String?>(null) }

    val tiers = remember(plantingLevel, now, deadline) {
        FertilizerPlannerEngine.getFertilizerTiersWithDeadline(plantingLevel, now, deadline)
            .filter { FertilizerPlannerEngine.isDeadlineTier(it.tier) }
    }
    val recommendedTier = remember(tiers) { tiers.lastOrNull { it.status.fits } }
    val selectedTier = remember(tiers, wizardBags) { tiers.firstOrNull { it.bags == wizardBags } }
    val effectiveBags = selectedTier?.bags ?: recommendedTier?.bags
    val combos = remember(plantingLevel, targetFertilizer, effectiveBags) {
        if (effectiveBags == null) {
            emptyList()
        } else {
            FertilizerPlannerEngine.recommendFertilizerCombos(plantingLevel, targetFertilizer, effectiveBags)
        }
    }
    val selectedCombo = remember(combos, selectedComboId) {
        combos.firstOrNull { it.id == selectedComboId }
    }
    val selectedDeadline = remember(selectedCombo, now, deadline) {
        selectedCombo?.let {
            FertilizerPlannerEngine.evaluateFertilizerDeadline(now, deadline, it.evalResult.fermentMinutes)
        }
    }

    val fertName = stringResource(fertilizerNameRes(targetFertilizer))

    MaaCard(
        title = stringResource(R.string.compost_wizard_step_progress_fmt, step),
    ) {
        when (step) {
            1 -> {
                Text(
                    text = stringResource(R.string.compost_wizard_step1_title),
                    style = MaterialTheme.typography.titleSmall,
                    fontWeight = FontWeight.SemiBold,
                )
                Text(
                    text = stringResource(R.string.compost_wizard_step1_hint),
                    style = MaterialTheme.typography.bodySmall,
                    color = MaterialTheme.colorScheme.onSurfaceVariant,
                )
                Column(verticalArrangement = Arrangement.spacedBy(MaaDesignTokens.Spacing.xs)) {
                    FertilizerId.entries.forEach { fert ->
                        val isSelected = fert == targetFertilizer
                        Surface(
                            modifier = Modifier
                                .fillMaxWidth()
                                .clip(RoundedCornerShape(12.dp))
                                .clickable { onTargetFertilizerChange(fert) },
                            shape = RoundedCornerShape(12.dp),
                            color = if (isSelected) {
                                MaterialTheme.colorScheme.primaryContainer.copy(alpha = 0.55f)
                            } else {
                                MaterialTheme.colorScheme.surfaceVariant.copy(alpha = 0.35f)
                            },
                            border = BorderStroke(
                                width = if (isSelected) 1.5.dp else 1.dp,
                                color = if (isSelected) {
                                    MaterialTheme.colorScheme.primary
                                } else {
                                    MaterialTheme.colorScheme.outlineVariant
                                },
                            ),
                        ) {
                            Column(
                                modifier = Modifier.padding(MaaDesignTokens.Spacing.sm),
                                verticalArrangement = Arrangement.spacedBy(4.dp),
                            ) {
                                Row(
                                    verticalAlignment = Alignment.CenterVertically,
                                    horizontalArrangement = Arrangement.spacedBy(6.dp),
                                ) {
                                    if (isSelected) {
                                        Icon(
                                            imageVector = Icons.Outlined.Check,
                                            contentDescription = null,
                                            tint = MaterialTheme.colorScheme.primary,
                                            modifier = Modifier.size(16.dp),
                                        )
                                    }
                                    Text(
                                        text = stringResource(fertilizerNameRes(fert)),
                                        style = MaterialTheme.typography.titleSmall,
                                        fontWeight = FontWeight.Bold,
                                    )
                                }
                                Text(
                                    text = stringResource(fertilizerCondRes(fert)),
                                    style = MaterialTheme.typography.bodySmall,
                                    color = MaterialTheme.colorScheme.onSurfaceVariant,
                                )
                            }
                        }
                    }
                }
                Row(
                    modifier = Modifier.fillMaxWidth(),
                    horizontalArrangement = Arrangement.End,
                ) {
                    MaaButton(
                        onClick = {
                            selectedComboId = null
                            step = 2
                        },
                    ) {
                        Text(text = stringResource(R.string.compost_wizard_next))
                    }
                }
            }

            2 -> {
                Text(
                    text = stringResource(R.string.compost_wizard_step2_title),
                    style = MaterialTheme.typography.titleSmall,
                    fontWeight = FontWeight.SemiBold,
                )
                Text(
                    text = stringResource(R.string.compost_wizard_step2_hint),
                    style = MaterialTheme.typography.bodySmall,
                    color = MaterialTheme.colorScheme.onSurfaceVariant,
                )

                PlantingLevelSelector(
                    plantingLevel = plantingLevel,
                    onSelectLevel = { level ->
                        if (FertilizerPlannerEngine.getFertilizerTiersForLevel(level).none { it.bags == wizardBags }) {
                            wizardBags = null
                        }
                        onLevelChange(level)
                    },
                )

                FertilizerDeadlinePlannerContent(
                    plantingLevel = plantingLevel,
                    now = now,
                    deadline = deadline,
                    onDeadlineChange = onDeadlineChange,
                    currentBags = effectiveBags ?: -1,
                    onPickBags = { wizardBags = it },
                )

                if (effectiveBags == null) {
                    PlannerWarningBanner(text = stringResource(R.string.compost_wizard_no_tier))
                }

                Row(
                    modifier = Modifier.fillMaxWidth(),
                    horizontalArrangement = Arrangement.SpaceBetween,
                ) {
                    MaaOutlinedButton(onClick = { step = 1 }) {
                        Text(text = stringResource(R.string.compost_wizard_prev))
                    }
                    MaaButton(
                        enabled = effectiveBags != null,
                        onClick = {
                            wizardBags = effectiveBags
                            selectedComboId = null
                            step = 3
                        },
                    ) {
                        Text(text = stringResource(R.string.compost_wizard_next))
                    }
                }
            }

            else -> {
                Text(
                    text = stringResource(R.string.compost_wizard_step3_title),
                    style = MaterialTheme.typography.titleSmall,
                    fontWeight = FontWeight.SemiBold,
                )
                Text(
                    text = stringResource(R.string.compost_wizard_step3_hint),
                    style = MaterialTheme.typography.bodySmall,
                    color = MaterialTheme.colorScheme.onSurfaceVariant,
                )

                if (selectedCombo != null && selectedDeadline != null) {
                    val palette = MaaTheme.palette
                    Surface(
                        modifier = Modifier.fillMaxWidth(),
                        shape = RoundedCornerShape(12.dp),
                        color = MaterialTheme.colorScheme.primaryContainer.copy(alpha = 0.35f),
                        border = BorderStroke(1.dp, MaterialTheme.colorScheme.primary.copy(alpha = 0.6f)),
                    ) {
                        Column(
                            modifier = Modifier.padding(MaaDesignTokens.Spacing.md),
                            verticalArrangement = Arrangement.spacedBy(MaaDesignTokens.Spacing.sm),
                        ) {
                            Row(
                                verticalAlignment = Alignment.CenterVertically,
                                horizontalArrangement = Arrangement.spacedBy(6.dp),
                            ) {
                                Icon(
                                    imageVector = Icons.Outlined.CheckCircle,
                                    contentDescription = null,
                                    tint = MaterialTheme.colorScheme.primary,
                                    modifier = Modifier.size(18.dp),
                                )
                                Text(
                                    text = stringResource(R.string.compost_wizard_final_title),
                                    style = MaterialTheme.typography.titleSmall,
                                    fontWeight = FontWeight.Bold,
                                )
                            }
                            ComboMaterialChips(items = selectedCombo.items)
                            Text(
                                text = stringResource(
                                    R.string.compost_wizard_final_summary_fmt,
                                    selectedCombo.evalResult.outputBags,
                                    formatDurationShort(selectedCombo.evalResult.fermentMinutes),
                                    selectedDeadline.finishClock,
                                ),
                                style = MaterialTheme.typography.bodySmall,
                                fontWeight = FontWeight.SemiBold,
                            )
                            Row(
                                verticalAlignment = Alignment.CenterVertically,
                                horizontalArrangement = Arrangement.spacedBy(MaaDesignTokens.Spacing.xs),
                            ) {
                                Text(
                                    text = "N:${formatOneDecimal(selectedCombo.evalResult.totalN)} " +
                                        "P:${formatOneDecimal(selectedCombo.evalResult.totalP)} " +
                                        "K:${formatOneDecimal(selectedCombo.evalResult.totalK)} · " +
                                        stringResource(
                                            R.string.compost_calc_items_count_fmt,
                                            selectedCombo.evalResult.totalItems,
                                            FertilizerPlannerEngine.MAX_FERTILIZER_INPUT_ITEMS,
                                        ),
                                    style = MaterialTheme.typography.labelSmall,
                                    color = MaterialTheme.colorScheme.onSurfaceVariant,
                                    modifier = Modifier.weight(1f),
                                )
                                MaaToneBadge(
                                    text = if (selectedDeadline.fits) {
                                        stringResource(R.string.compost_deadline_fits)
                                    } else {
                                        stringResource(R.string.compost_deadline_misses_fmt, selectedDeadline.finishClock)
                                    },
                                    tone = if (selectedDeadline.fits) palette.success else palette.warning,
                                )
                            }
                            FlowRow(
                                horizontalArrangement = Arrangement.spacedBy(MaaDesignTokens.Spacing.xs),
                                verticalArrangement = Arrangement.spacedBy(MaaDesignTokens.Spacing.xs),
                            ) {
                                MaaOutlinedButton(onClick = { selectedComboId = null }) {
                                    Text(text = stringResource(R.string.compost_wizard_reselect))
                                }
                                MaaOutlinedButton(
                                    onClick = {
                                        onApplyToCalculator(
                                            selectedCombo.items,
                                            selectedCombo.evalResult.outputBags,
                                        )
                                    },
                                ) {
                                    Text(text = stringResource(R.string.compost_wizard_apply_calc))
                                }
                                MaaButton(
                                    onClick = {
                                        onStartTimer(selectedCombo.evalResult.outputBags, fertName)
                                    },
                                ) {
                                    Text(text = stringResource(R.string.compost_wizard_start_timer))
                                }
                            }
                        }
                    }
                } else {
                    Column(verticalArrangement = Arrangement.spacedBy(MaaDesignTokens.Spacing.xs)) {
                        combos.forEach { combo ->
                            ComboOptionCard(
                                combo = combo,
                                actionLabel = stringResource(R.string.compost_wizard_choose_combo),
                                onSelect = { selectedComboId = combo.id },
                            )
                        }
                    }
                    Row(
                        modifier = Modifier.fillMaxWidth(),
                        horizontalArrangement = Arrangement.Start,
                    ) {
                        MaaOutlinedButton(
                            onClick = {
                                selectedComboId = null
                                step = 2
                            },
                        ) {
                            Text(text = stringResource(R.string.compost_wizard_prev))
                        }
                    }
                }
            }
        }
    }
}

@OptIn(ExperimentalLayoutApi::class)
@Composable
private fun FertilizerCalculatorSection(
    plantingLevel: Int,
    onLevelChange: (Int) -> Unit,
    targetFertilizer: FertilizerId,
    onTargetFertilizerChange: (FertilizerId) -> Unit,
    targetBags: Int,
    onTargetBagsChange: (Int) -> Unit,
    blendInputs: List<FertilizerInputItem>,
    onBlendInputsChange: (List<FertilizerInputItem>) -> Unit,
    now: LocalDateTime,
    deadline: LocalDateTime,
    onDeadlineChange: (LocalDateTime) -> Unit,
    onStartTimer: (bags: Int, label: String) -> Unit,
) {
    val blendEval = remember(plantingLevel, blendInputs) {
        FertilizerPlannerEngine.evaluateFertilizerBlend(plantingLevel, blendInputs)
    }
    val recommendedCombos = remember(plantingLevel, targetFertilizer, targetBags) {
        FertilizerPlannerEngine.recommendFertilizerCombos(plantingLevel, targetFertilizer, targetBags)
    }
    val fertName = stringResource(fertilizerNameRes(targetFertilizer))

    MaaCard(title = stringResource(R.string.compost_deadline_panel_title)) {
        PlantingLevelSelector(
            plantingLevel = plantingLevel,
            onSelectLevel = onLevelChange,
        )
        Text(
            text = stringResource(R.string.compost_target_fert_label),
            style = MaterialTheme.typography.labelMedium,
            fontWeight = FontWeight.SemiBold,
        )
        FlowRow(
            horizontalArrangement = Arrangement.spacedBy(6.dp),
            verticalArrangement = Arrangement.spacedBy(6.dp),
        ) {
            FertilizerId.entries.forEach { fert ->
                MaaChoiceChip(
                    label = stringResource(fertilizerNameRes(fert)),
                    selected = targetFertilizer == fert,
                    onClick = { onTargetFertilizerChange(fert) },
                )
            }
        }
        HorizontalDivider()
        FertilizerDeadlinePlannerContent(
            plantingLevel = plantingLevel,
            now = now,
            deadline = deadline,
            onDeadlineChange = onDeadlineChange,
            currentBags = targetBags,
            onPickBags = onTargetBagsChange,
        )
    }

    BlendSummaryCard(
        blendEval = blendEval,
        onStartTimer = if (blendEval.outputBags > 0 && !blendEval.exceedsItemLimit) {
            { onStartTimer(blendEval.outputBags, fertName) }
        } else {
            null
        },
    )

    MaaCard(
        title = stringResource(R.string.compost_calc_combos_title),
    ) {
        Column(verticalArrangement = Arrangement.spacedBy(MaaDesignTokens.Spacing.xs)) {
            recommendedCombos.forEach { combo ->
                ComboOptionCard(
                    combo = combo,
                    actionLabel = stringResource(R.string.compost_calc_apply_combo),
                    onSelect = { onBlendInputsChange(combo.items) },
                )
            }
        }
    }

    MaaCard(
        title = stringResource(R.string.compost_calc_materials_title),
        trailing = {
            if (blendInputs.isNotEmpty()) {
                TextButton(onClick = { onBlendInputsChange(emptyList()) }) {
                    Text(text = stringResource(R.string.compost_calc_clear_inputs))
                }
            }
        },
    ) {
        Column(verticalArrangement = Arrangement.spacedBy(MaaDesignTokens.Spacing.xs)) {
            FertilizerPlannerEngine.MATERIALS.forEach { material ->
                MaterialAdjustRow(
                    material = material,
                    inputs = blendInputs,
                    onInputsChange = onBlendInputsChange,
                )
            }
        }
    }
}

@OptIn(ExperimentalLayoutApi::class)
@Composable
private fun FertilizerDeadlinePlannerContent(
    plantingLevel: Int,
    now: LocalDateTime,
    deadline: LocalDateTime,
    onDeadlineChange: (LocalDateTime) -> Unit,
    currentBags: Int,
    onPickBags: (Int) -> Unit,
) {
    val palette = MaaTheme.palette
    var showTimePicker by rememberSaveable { mutableStateOf(false) }

    val tiers = remember(plantingLevel, now, deadline) {
        FertilizerPlannerEngine.getFertilizerTiersWithDeadline(plantingLevel, now, deadline)
            .filter { FertilizerPlannerEngine.isDeadlineTier(it.tier) }
    }
    val available = remember(now, deadline) {
        FertilizerPlannerEngine.minutesUntilDeadline(now, deadline)
    }
    val fitting = remember(tiers) { tiers.filter { it.status.fits } }
    val recommended = remember(fitting) { fitting.lastOrNull() }
    val current = remember(tiers, currentBags) { tiers.firstOrNull { it.bags == currentBags } }
    val maxTierMinutes = tiers.lastOrNull()?.minutes ?: FertilizerPlannerEngine.MAX_DEADLINE_TIER_MINUTES
    val allTiersFit = tiers.isNotEmpty() && fitting.size == tiers.size

    val clock = FertilizerPlannerEngine.formatClockMinutes(deadline.hour * 60 + deadline.minute)
    val isTomorrow = deadline.toLocalDate() != now.toLocalDate() && deadline.isAfter(now)
    val progress = (available.toFloat() / FertilizerPlannerEngine.MAX_DEADLINE_TIER_MINUTES.toFloat())
        .coerceIn(0.04f, 1f)

    Column(verticalArrangement = Arrangement.spacedBy(MaaDesignTokens.Spacing.sm)) {
        Row(
            modifier = Modifier.fillMaxWidth(),
            horizontalArrangement = Arrangement.SpaceBetween,
            verticalAlignment = Alignment.CenterVertically,
        ) {
            Text(
                text = stringResource(R.string.compost_deadline_title),
                style = MaterialTheme.typography.labelMedium,
                fontWeight = FontWeight.SemiBold,
            )
            MaaToneBadge(
                text = if (isTomorrow) {
                    stringResource(R.string.compost_deadline_badge_tomorrow_fmt, clock)
                } else {
                    stringResource(R.string.compost_deadline_badge_today_fmt, clock)
                },
                tone = palette.info,
            )
        }

        FlowRow(
            horizontalArrangement = Arrangement.spacedBy(6.dp),
            verticalArrangement = Arrangement.spacedBy(6.dp),
        ) {
            MaaOutlinedButton(onClick = { showTimePicker = true }) {
                Icon(
                    imageVector = Icons.Outlined.Schedule,
                    contentDescription = null,
                    modifier = Modifier.size(16.dp),
                )
                Spacer(Modifier.size(6.dp))
                Text(text = stringResource(R.string.compost_deadline_pick_time_fmt, clock))
            }
            MaaChoiceChip(
                label = stringResource(R.string.compost_deadline_day_today),
                selected = !isTomorrow,
                onClick = {
                    FertilizerPlannerEngine.deadlineAt(now, clock, DeadlineDay.TODAY)?.let(onDeadlineChange)
                },
            )
            MaaChoiceChip(
                label = stringResource(R.string.compost_deadline_day_tomorrow),
                selected = isTomorrow,
                onClick = {
                    FertilizerPlannerEngine.deadlineAt(now, clock, DeadlineDay.TOMORROW)?.let(onDeadlineChange)
                },
            )
        }

        Row(
            modifier = Modifier.fillMaxWidth(),
            horizontalArrangement = Arrangement.SpaceBetween,
            verticalAlignment = Alignment.CenterVertically,
        ) {
            Text(
                text = stringResource(R.string.compost_deadline_remaining_fmt, formatDurationShort(available)),
                style = MaterialTheme.typography.bodySmall,
                fontWeight = FontWeight.SemiBold,
            )
            MaaToneBadge(
                text = when {
                    allTiersFit -> stringResource(
                        R.string.compost_deadline_status_plenty_fmt,
                        formatDurationShort(maxTierMinutes),
                    )
                    recommended != null -> stringResource(
                        R.string.compost_deadline_status_partial_fmt,
                        recommended.bags,
                    )
                    else -> stringResource(R.string.compost_deadline_status_tight)
                },
                tone = when {
                    allTiersFit -> palette.success
                    recommended != null -> palette.info
                    else -> palette.warning
                },
            )
        }

        LinearProgressIndicator(
            progress = { progress },
            modifier = Modifier
                .fillMaxWidth()
                .height(6.dp)
                .clip(RoundedCornerShape(3.dp)),
        )

        Text(
            text = stringResource(R.string.compost_deadline_presets_title),
            style = MaterialTheme.typography.labelSmall,
            color = MaterialTheme.colorScheme.onSurfaceVariant,
        )
        FlowRow(
            horizontalArrangement = Arrangement.spacedBy(6.dp),
            verticalArrangement = Arrangement.spacedBy(6.dp),
        ) {
            QUICK_PRESETS.forEach { preset ->
                val targetTime = FertilizerPlannerEngine.deadlineAt(now, preset.clock, preset.day)
                val selected = targetTime != null && targetTime == deadline
                MaaChoiceChip(
                    label = "${preset.display} ${stringResource(preset.labelRes)}",
                    selected = selected,
                    onClick = { targetTime?.let(onDeadlineChange) },
                )
            }
            OFFSET_DELTAS.forEach { (label, deltaMinutes) ->
                MaaChoiceChip(
                    label = label,
                    selected = false,
                    onClick = {
                        onDeadlineChange(FertilizerPlannerEngine.shiftDeadline(now, deadline, deltaMinutes))
                    },
                )
            }
        }

        if (recommended != null) {
            Surface(
                modifier = Modifier.fillMaxWidth(),
                shape = RoundedCornerShape(10.dp),
                color = MaterialTheme.colorScheme.primaryContainer.copy(alpha = 0.28f),
                border = BorderStroke(1.dp, MaterialTheme.colorScheme.primary.copy(alpha = 0.35f)),
            ) {
                Column(
                    modifier = Modifier.padding(MaaDesignTokens.Spacing.sm),
                    verticalArrangement = Arrangement.spacedBy(6.dp),
                ) {
                    Row(
                        horizontalArrangement = Arrangement.spacedBy(6.dp),
                        verticalAlignment = Alignment.Top,
                    ) {
                        Icon(
                            imageVector = Icons.Outlined.Info,
                            contentDescription = null,
                            tint = MaterialTheme.colorScheme.primary,
                            modifier = Modifier.size(16.dp),
                        )
                        Text(
                            text = stringResource(
                                R.string.compost_deadline_tip_fmt,
                                available,
                                recommended.bags,
                                formatDurationShort(recommended.minutes),
                                recommended.status.finishClock,
                            ),
                            style = MaterialTheme.typography.bodySmall,
                        )
                    }
                    if (currentBags != recommended.bags) {
                        Row(
                            modifier = Modifier.fillMaxWidth(),
                            horizontalArrangement = Arrangement.End,
                        ) {
                            TextButton(onClick = { onPickBags(recommended.bags) }) {
                                Text(
                                    text = stringResource(
                                        R.string.compost_deadline_use_recommended_fmt,
                                        recommended.bags,
                                    ),
                                )
                            }
                        }
                    }
                }
            }
        } else {
            PlannerWarningBanner(text = stringResource(R.string.compost_deadline_no_fit))
        }

        FlowRow(
            horizontalArrangement = Arrangement.spacedBy(6.dp),
            verticalArrangement = Arrangement.spacedBy(6.dp),
        ) {
            tiers.forEach { tier ->
                val isSelected = tier.bags == currentBags
                val isBest = recommended?.bags == tier.bags
                Surface(
                    modifier = Modifier
                        .clip(RoundedCornerShape(10.dp))
                        .clickable { onPickBags(tier.bags) },
                    shape = RoundedCornerShape(10.dp),
                    color = if (isSelected) {
                        MaterialTheme.colorScheme.primaryContainer.copy(alpha = 0.6f)
                    } else {
                        MaterialTheme.colorScheme.surfaceVariant.copy(alpha = 0.35f)
                    },
                    border = BorderStroke(
                        width = if (isSelected) 1.5.dp else 1.dp,
                        color = if (isSelected) {
                            MaterialTheme.colorScheme.primary
                        } else {
                            MaterialTheme.colorScheme.outlineVariant
                        },
                    ),
                ) {
                    Column(
                        modifier = Modifier.padding(horizontal = 10.dp, vertical = 6.dp),
                        verticalArrangement = Arrangement.spacedBy(2.dp),
                    ) {
                        Row(
                            verticalAlignment = Alignment.CenterVertically,
                            horizontalArrangement = Arrangement.spacedBy(4.dp),
                        ) {
                            Text(
                                text = stringResource(R.string.compost_bags_chip_fmt, tier.bags),
                                style = MaterialTheme.typography.labelMedium,
                                fontWeight = FontWeight.Bold,
                            )
                            if (isBest) {
                                Text(
                                    text = stringResource(R.string.compost_deadline_recommended),
                                    style = MaterialTheme.typography.labelSmall,
                                    color = palette.success.content,
                                    fontWeight = FontWeight.Bold,
                                )
                            }
                        }
                        Text(
                            text = if (tier.status.fits) {
                                stringResource(R.string.compost_deadline_finish_by_fmt, tier.status.finishClock)
                            } else {
                                stringResource(R.string.compost_deadline_misses_fmt, tier.status.finishClock)
                            },
                            style = MaterialTheme.typography.labelSmall,
                            color = if (tier.status.fits) palette.success.content else palette.warning.content,
                        )
                    }
                }
            }
        }

        if (current != null && !current.status.fits) {
            PlannerWarningBanner(
                text = stringResource(
                    R.string.compost_deadline_current_misses_fmt,
                    currentBags,
                    current.status.finishClock,
                    clock,
                ),
                actionLabel = recommended?.let {
                    stringResource(R.string.compost_deadline_use_recommended_fmt, it.bags)
                },
                onAction = recommended?.let { rec -> { onPickBags(rec.bags) } },
            )
        }
    }

    if (showTimePicker) {
        MaaTimePickerDialog(
            initial = LocalTime.of(deadline.hour, deadline.minute),
            onConfirm = { picked ->
                val newClock = FertilizerPlannerEngine.formatClockMinutes(picked.hour * 60 + picked.minute)
                val targetDay = if (isTomorrow) DeadlineDay.TOMORROW else DeadlineDay.TODAY
                FertilizerPlannerEngine.deadlineAt(now, newClock, targetDay)?.let(onDeadlineChange)
                showTimePicker = false
            },
            onDismiss = { showTimePicker = false },
        )
    }
}

@OptIn(ExperimentalLayoutApi::class)
@Composable
private fun PlantingLevelSelector(
    plantingLevel: Int,
    onSelectLevel: (Int) -> Unit,
) {
    Column(verticalArrangement = Arrangement.spacedBy(6.dp)) {
        Text(
            text = "${stringResource(R.string.compost_planting_level_label)}: " +
                stringResource(
                    R.string.compost_planting_level_chip_fmt,
                    plantingLevel,
                    FertilizerPlannerEngine.maxBagsForLevel(plantingLevel),
                ),
            style = MaterialTheme.typography.labelMedium,
            fontWeight = FontWeight.SemiBold,
        )
        FlowRow(
            horizontalArrangement = Arrangement.spacedBy(6.dp),
            verticalArrangement = Arrangement.spacedBy(6.dp),
        ) {
            for (lv in FertilizerPlannerEngine.MIN_PLANTING_LEVEL..FertilizerPlannerEngine.MAX_PLANTING_LEVEL) {
                MaaChoiceChip(
                    label = "Lv.$lv",
                    selected = lv == plantingLevel,
                    onClick = { onSelectLevel(lv) },
                )
            }
        }
    }
}

@OptIn(ExperimentalLayoutApi::class)
@Composable
private fun BlendSummaryCard(
    blendEval: FertilizerBlendEvaluation,
    onStartTimer: (() -> Unit)?,
) {
    val palette = MaaTheme.palette
    MaaCard(title = stringResource(R.string.compost_calc_summary_title)) {
        Text(
            text = stringResource(
                R.string.compost_calc_npk_fmt,
                formatOneDecimal(blendEval.totalN),
                formatOneDecimal(blendEval.totalP),
                formatOneDecimal(blendEval.totalK),
                formatOneDecimal(blendEval.totalScore),
            ),
            style = MaterialTheme.typography.bodyMedium.copy(fontFeatureSettings = "tnum"),
            fontWeight = FontWeight.SemiBold,
        )
        Row(
            modifier = Modifier.fillMaxWidth(),
            horizontalArrangement = Arrangement.SpaceBetween,
            verticalAlignment = Alignment.CenterVertically,
        ) {
            Text(
                text = stringResource(
                    R.string.compost_calc_output_fmt,
                    blendEval.outputBags,
                    formatDurationShort(blendEval.fermentMinutes),
                ),
                style = MaterialTheme.typography.bodySmall,
                fontWeight = FontWeight.Medium,
            )
            Text(
                text = stringResource(
                    R.string.compost_calc_items_count_fmt,
                    blendEval.totalItems,
                    FertilizerPlannerEngine.MAX_FERTILIZER_INPUT_ITEMS,
                ),
                style = MaterialTheme.typography.labelSmall,
                color = if (blendEval.exceedsItemLimit) {
                    MaterialTheme.colorScheme.error
                } else {
                    MaterialTheme.colorScheme.onSurfaceVariant
                },
            )
        }
        FlowRow(
            horizontalArrangement = Arrangement.spacedBy(6.dp),
            verticalArrangement = Arrangement.spacedBy(6.dp),
        ) {
            FertilizerId.entries.forEach { fert ->
                val pct = ((blendEval.probabilities[fert] ?: 0.0) * 100.0).roundToInt()
                val boosted = (fert == FertilizerId.SUPERIOR && blendEval.triggeredBonus.name == "SUPERIOR") ||
                    (fert == FertilizerId.FASTER && blendEval.triggeredBonus.name == "FASTER")
                MaaToneBadge(
                    text = stringResource(
                        R.string.compost_calc_prob_fmt,
                        stringResource(fertilizerNameRes(fert)),
                        pct,
                    ),
                    tone = if (boosted) palette.success else palette.info,
                )
            }
        }
        if (blendEval.exceedsItemLimit) {
            PlannerWarningBanner(
                text = stringResource(
                    R.string.compost_calc_limit_exceeded_fmt,
                    blendEval.totalItems,
                    FertilizerPlannerEngine.MAX_FERTILIZER_INPUT_ITEMS,
                ),
            )
        } else if (blendEval.nextTier != null && blendEval.overflowScore > 0.0) {
            Text(
                text = stringResource(
                    R.string.compost_calc_overflow_fmt,
                    formatOneDecimal(blendEval.overflowScore),
                    blendEval.nextTier.bags,
                    formatOneDecimal(blendEval.pointsToNextTier),
                ),
                style = MaterialTheme.typography.labelSmall,
                color = MaterialTheme.colorScheme.onSurfaceVariant,
            )
        }
        if (onStartTimer != null) {
            Row(
                modifier = Modifier.fillMaxWidth(),
                horizontalArrangement = Arrangement.End,
            ) {
                MaaButton(onClick = onStartTimer) {
                    Text(text = stringResource(R.string.compost_wizard_start_timer))
                }
            }
        }
    }
}

@Composable
private fun MaterialAdjustRow(
    material: FertilizerMaterialDef,
    inputs: List<FertilizerInputItem>,
    onInputsChange: (List<FertilizerInputItem>) -> Unit,
) {
    val existing = inputs.firstOrNull { it.materialId == material.id }
    val rank = existing?.rank ?: MaterialRank.NORMAL
    val count = existing?.count ?: 0

    fun update(newRank: MaterialRank, newCount: Int) {
        val clamped = newCount.coerceIn(0, FertilizerPlannerEngine.MAX_FERTILIZER_INPUT_ITEMS)
        val filtered = inputs.filterNot { it.materialId == material.id }
        val next = if (clamped > 0) {
            filtered + FertilizerInputItem(material.id, newRank, clamped)
        } else {
            filtered
        }
        onInputsChange(next)
    }

    Row(
        modifier = Modifier.fillMaxWidth(),
        verticalAlignment = Alignment.CenterVertically,
        horizontalArrangement = Arrangement.spacedBy(6.dp),
    ) {
        Column(modifier = Modifier.weight(1f)) {
            Text(
                text = stringResource(materialNameRes(material.id)),
                style = MaterialTheme.typography.bodySmall,
                fontWeight = FontWeight.Medium,
                maxLines = 1,
                overflow = TextOverflow.Ellipsis,
            )
            Text(
                text = "N:${formatOneDecimal(material.nByRank[rank.index])} " +
                    "P:${formatOneDecimal(material.pByRank[rank.index])} " +
                    "K:${formatOneDecimal(material.kByRank[rank.index])} · " +
                    "${formatOneDecimal(material.scoreByRank[rank.index])}pt",
                style = MaterialTheme.typography.labelSmall,
                color = MaterialTheme.colorScheme.onSurfaceVariant,
            )
        }
        TextButton(
            onClick = {
                val nextRank = MaterialRank.fromIndex((rank.index + 1) % MaterialRank.entries.size)
                if (count > 0) update(nextRank, count) else update(nextRank, 1)
            },
        ) {
            Text(
                text = stringResource(rankLabelRes(rank)),
                style = MaterialTheme.typography.labelSmall,
            )
        }
        IconButton(
            onClick = { update(rank, count - 1) },
            enabled = count > 0,
            modifier = Modifier.size(32.dp),
        ) {
            Icon(
                imageVector = Icons.Outlined.Remove,
                contentDescription = null,
                modifier = Modifier.size(16.dp),
            )
        }
        Text(
            text = count.toString(),
            style = MaterialTheme.typography.bodySmall.copy(fontFeatureSettings = "tnum"),
            fontWeight = FontWeight.Bold,
        )
        IconButton(
            onClick = { update(rank, count + 1) },
            modifier = Modifier.size(32.dp),
        ) {
            Icon(
                imageVector = Icons.Outlined.Add,
                contentDescription = null,
                modifier = Modifier.size(16.dp),
            )
        }
    }
}

@Composable
private fun ComboOptionCard(
    combo: RecommendedFertilizerCombo,
    actionLabel: String,
    onSelect: () -> Unit,
) {
    Surface(
        modifier = Modifier
            .fillMaxWidth()
            .clip(RoundedCornerShape(12.dp))
            .clickable(onClick = onSelect),
        shape = RoundedCornerShape(12.dp),
        color = MaterialTheme.colorScheme.surfaceVariant.copy(alpha = 0.35f),
        border = BorderStroke(1.dp, MaterialTheme.colorScheme.outlineVariant),
    ) {
        Column(
            modifier = Modifier.padding(MaaDesignTokens.Spacing.sm),
            verticalArrangement = Arrangement.spacedBy(6.dp),
        ) {
            Row(
                modifier = Modifier.fillMaxWidth(),
                horizontalArrangement = Arrangement.SpaceBetween,
                verticalAlignment = Alignment.Top,
            ) {
                Column(modifier = Modifier.weight(1f)) {
                    Text(
                        text = stringResource(comboTitleRes(combo.key)),
                        style = MaterialTheme.typography.titleSmall,
                        fontWeight = FontWeight.Bold,
                    )
                    Text(
                        text = stringResource(comboNoteRes(combo.key)),
                        style = MaterialTheme.typography.bodySmall,
                        color = MaterialTheme.colorScheme.onSurfaceVariant,
                    )
                }
                TextButton(onClick = onSelect) {
                    Text(text = actionLabel)
                }
            }
            ComboMaterialChips(items = combo.items)
            Text(
                text = "N:${formatOneDecimal(combo.evalResult.totalN)} " +
                    "P:${formatOneDecimal(combo.evalResult.totalP)} " +
                    "K:${formatOneDecimal(combo.evalResult.totalK)} · " +
                    stringResource(
                        R.string.compost_calc_items_count_fmt,
                        combo.evalResult.totalItems,
                        FertilizerPlannerEngine.MAX_FERTILIZER_INPUT_ITEMS,
                    ) + " · " +
                    stringResource(R.string.compost_bags_chip_fmt, combo.evalResult.outputBags),
                style = MaterialTheme.typography.labelSmall.copy(fontFeatureSettings = "tnum"),
                color = MaterialTheme.colorScheme.onSurfaceVariant,
            )
        }
    }
}

@OptIn(ExperimentalLayoutApi::class)
@Composable
private fun ComboMaterialChips(items: List<FertilizerInputItem>) {
    FlowRow(
        horizontalArrangement = Arrangement.spacedBy(6.dp),
        verticalArrangement = Arrangement.spacedBy(6.dp),
    ) {
        items.forEach { item ->
            Surface(
                shape = RoundedCornerShape(8.dp),
                color = MaterialTheme.colorScheme.surface,
                border = BorderStroke(1.dp, MaterialTheme.colorScheme.outlineVariant),
            ) {
                Text(
                    text = "${stringResource(materialNameRes(item.materialId))} " +
                        "(${stringResource(rankLabelRes(item.rank))}) ×${item.count}",
                    style = MaterialTheme.typography.labelSmall,
                    modifier = Modifier.padding(horizontal = 8.dp, vertical = 4.dp),
                )
            }
        }
    }
}

@Composable
private fun PlannerWarningBanner(
    text: String,
    actionLabel: String? = null,
    onAction: (() -> Unit)? = null,
) {
    val palette = MaaTheme.palette
    Surface(
        modifier = Modifier.fillMaxWidth(),
        shape = RoundedCornerShape(10.dp),
        color = palette.warning.container.copy(alpha = 0.65f),
        border = BorderStroke(1.dp, palette.warning.content.copy(alpha = 0.45f)),
    ) {
        Column(
            modifier = Modifier.padding(MaaDesignTokens.Spacing.sm),
            verticalArrangement = Arrangement.spacedBy(4.dp),
        ) {
            Row(
                horizontalArrangement = Arrangement.spacedBy(6.dp),
                verticalAlignment = Alignment.Top,
            ) {
                Icon(
                    imageVector = Icons.Outlined.WarningAmber,
                    contentDescription = null,
                    tint = palette.warning.content,
                    modifier = Modifier.size(16.dp),
                )
                Text(
                    text = text,
                    style = MaterialTheme.typography.bodySmall,
                    color = MaterialTheme.colorScheme.onSurface,
                )
            }
            if (actionLabel != null && onAction != null) {
                Row(
                    modifier = Modifier.fillMaxWidth(),
                    horizontalArrangement = Arrangement.End,
                ) {
                    TextButton(onClick = onAction) {
                        Text(text = actionLabel)
                    }
                }
            }
        }
    }
}

private fun formatDurationShort(totalMinutes: Int): String {
    val safe = totalMinutes.coerceAtLeast(0)
    val h = safe / 60
    val m = safe % 60
    return when {
        h > 0 && m > 0 -> "${h}h${m}m"
        h > 0 -> "${h}h"
        else -> "${m}m"
    }
}

private fun formatOneDecimal(value: Double): String {
    val rounded = (value * 10.0).roundToInt()
    return if (rounded % 10 == 0) {
        (rounded / 10).toString()
    } else {
        "${rounded / 10}.${kotlin.math.abs(rounded % 10)}"
    }
}

@StringRes
private fun fertilizerNameRes(id: FertilizerId): Int = when (id) {
    FertilizerId.PROLIFIC -> R.string.compost_fert_prolific
    FertilizerId.SUPERIOR -> R.string.compost_fert_superior
    FertilizerId.FASTER -> R.string.compost_fert_faster
}

@StringRes
private fun fertilizerCondRes(id: FertilizerId): Int = when (id) {
    FertilizerId.PROLIFIC -> R.string.compost_fert_prolific_cond
    FertilizerId.SUPERIOR -> R.string.compost_fert_superior_cond
    FertilizerId.FASTER -> R.string.compost_fert_faster_cond
}

@StringRes
private fun rankLabelRes(rank: MaterialRank): Int = when (rank) {
    MaterialRank.NORMAL -> R.string.compost_rank_normal
    MaterialRank.GOOD -> R.string.compost_rank_good
    MaterialRank.PURPLE -> R.string.compost_rank_purple
    MaterialRank.GOLD -> R.string.compost_rank_gold
}

@StringRes
private fun materialNameRes(materialId: String): Int = when (materialId) {
    "withered" -> R.string.compost_mat_withered
    "grass" -> R.string.compost_mat_grass
    "bush" -> R.string.compost_mat_bush
    "tree" -> R.string.compost_mat_tree
    "crop_fruit" -> R.string.compost_mat_crop_fruit
    "mushroom" -> R.string.compost_mat_mushroom
    "wood_flower_ore" -> R.string.compost_mat_wood_flower_ore
    "resin" -> R.string.compost_mat_resin
    "fish_bug_sea" -> R.string.compost_mat_fish_bug_sea
    else -> R.string.compost_mat_beach_shell
}

@StringRes
private fun comboTitleRes(key: FertilizerComboKey): Int = when (key) {
    FertilizerComboKey.SUP_WITHERED,
    FertilizerComboKey.SUP_WITHERED_CAPPED,
    -> R.string.compost_combo_sup_withered_title
    FertilizerComboKey.SUP_CROP_WEED -> R.string.compost_combo_sup_crop_weed_title
    FertilizerComboKey.SUP_CROP_WEED_RESIN -> R.string.compost_combo_sup_crop_weed_resin_title
    FertilizerComboKey.SUP_RANK1 -> R.string.compost_combo_sup_rank1_title
    FertilizerComboKey.FAST_FISH -> R.string.compost_combo_fast_fish_title
    FertilizerComboKey.FAST_WITHERED -> R.string.compost_combo_fast_withered_title
    FertilizerComboKey.FAST_BEACH,
    FertilizerComboKey.FAST_BEACH_CAPPED,
    -> R.string.compost_combo_fast_beach_title
    FertilizerComboKey.PROLIFIC_WOOD,
    FertilizerComboKey.PROLIFIC_WOOD_CAPPED,
    -> R.string.compost_combo_prolific_wood_title
    FertilizerComboKey.PROLIFIC_RESIN -> R.string.compost_combo_prolific_resin_title
    FertilizerComboKey.PROLIFIC_WEED -> R.string.compost_combo_prolific_weed_title
    FertilizerComboKey.PROLIFIC_BUSH -> R.string.compost_combo_prolific_bush_title
}

@StringRes
private fun comboNoteRes(key: FertilizerComboKey): Int = when (key) {
    FertilizerComboKey.SUP_WITHERED -> R.string.compost_combo_sup_withered_note
    FertilizerComboKey.SUP_WITHERED_CAPPED -> R.string.compost_combo_sup_withered_capped_note
    FertilizerComboKey.SUP_CROP_WEED -> R.string.compost_combo_sup_crop_weed_note
    FertilizerComboKey.SUP_CROP_WEED_RESIN -> R.string.compost_combo_sup_crop_weed_resin_note
    FertilizerComboKey.SUP_RANK1 -> R.string.compost_combo_sup_rank1_note
    FertilizerComboKey.FAST_FISH -> R.string.compost_combo_fast_fish_note
    FertilizerComboKey.FAST_WITHERED -> R.string.compost_combo_fast_withered_note
    FertilizerComboKey.FAST_BEACH -> R.string.compost_combo_fast_beach_note
    FertilizerComboKey.FAST_BEACH_CAPPED -> R.string.compost_combo_fast_beach_capped_note
    FertilizerComboKey.PROLIFIC_WOOD -> R.string.compost_combo_prolific_wood_note
    FertilizerComboKey.PROLIFIC_WOOD_CAPPED -> R.string.compost_combo_prolific_wood_capped_note
    FertilizerComboKey.PROLIFIC_RESIN -> R.string.compost_combo_prolific_resin_note
    FertilizerComboKey.PROLIFIC_WEED -> R.string.compost_combo_prolific_weed_note
    FertilizerComboKey.PROLIFIC_BUSH -> R.string.compost_combo_prolific_bush_note
}
