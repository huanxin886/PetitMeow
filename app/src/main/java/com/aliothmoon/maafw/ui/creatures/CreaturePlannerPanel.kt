package com.aliothmoon.maafw.ui.creatures

import androidx.compose.foundation.BorderStroke
import androidx.compose.foundation.background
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
import androidx.compose.foundation.layout.padding
import androidx.compose.foundation.layout.size
import androidx.compose.foundation.lazy.LazyColumn
import androidx.compose.foundation.lazy.items
import androidx.compose.foundation.rememberScrollState
import androidx.compose.foundation.shape.CircleShape
import androidx.compose.foundation.shape.RoundedCornerShape
import androidx.compose.material.icons.Icons
import androidx.compose.material.icons.outlined.Add
import androidx.compose.material.icons.outlined.Check
import androidx.compose.material.icons.outlined.Clear
import androidx.compose.material.icons.outlined.Close
import androidx.compose.material.icons.outlined.CompareArrows
import androidx.compose.material.icons.outlined.DeleteOutline
import androidx.compose.material.icons.outlined.Explore
import androidx.compose.material.icons.outlined.PushPin
import androidx.compose.material.icons.outlined.Search
import androidx.compose.material3.Checkbox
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
import androidx.compose.ui.platform.LocalContext
import androidx.compose.ui.res.stringResource
import androidx.compose.ui.text.font.FontWeight
import androidx.compose.ui.text.style.TextOverflow
import androidx.compose.ui.unit.dp
import com.aliothmoon.maafw.R
import com.aliothmoon.maafw.creature.CreatureAreaFilter
import com.aliothmoon.maafw.creature.CreatureCompanionScope
import com.aliothmoon.maafw.creature.CreatureDisplayFormatter
import com.aliothmoon.maafw.creature.CreatureExcludeState
import com.aliothmoon.maafw.creature.CreatureFarmingPlan
import com.aliothmoon.maafw.creature.CreaturePlanSortMode
import com.aliothmoon.maafw.creature.CreaturePlannerEngine
import com.aliothmoon.maafw.creature.CreatureSeason
import com.aliothmoon.maafw.creature.CreatureStarseaScope
import com.aliothmoon.maafw.creature.CreatureTimeOfDay
import com.aliothmoon.maafw.creature.CreatureWeather
import com.aliothmoon.maafw.creature.PlannerTargetRegion
import com.aliothmoon.maafw.living.StarseaCatalog
import com.aliothmoon.maafw.theme.MaaDesignTokens
import com.aliothmoon.maafw.theme.MaaTheme
import com.aliothmoon.maafw.theme.MaaTone
import com.aliothmoon.maafw.ui.components.MaaCard
import com.aliothmoon.maafw.ui.components.MaaChoiceChip
import com.aliothmoon.maafw.ui.components.MaaEmptyState
import com.aliothmoon.maafw.ui.components.MaaOutlinedButton
import com.aliothmoon.maafw.ui.components.MaaToneBadge
import com.aliothmoon.maafw.ui.components.maaClickable
import com.aliothmoon.maafw.ui.handbook.HandbookItemIcon
import kotlin.math.roundToInt

private const val DEFAULT_TARGET_PREVIEW_PER_REGION = 4
private const val DEFAULT_COMPANION_PREVIEW = 10

/**
 * 生物捕捉计划器面板：
 * - 一键导入全部未拥有或按环境条件导入未拥有目标、一键移除已收集与清空；
 * - 独立的物理环境条件筛选与多维排除（个人图鉴筛选不会缩小计划器出没池）；
 * - 同栖息地与全种类伴生分析、最多 3 套钉选方案横向对比、星海星屿一键直达跳转。
 */
@OptIn(ExperimentalLayoutApi::class)
@Composable
fun CreaturePlannerPanel(
    state: CreatureWorkbenchUiState,
    onQueryChange: (String) -> Unit,
    onAreaChange: (CreatureAreaFilter) -> Unit,
    onSeasonChange: (CreatureSeason?) -> Unit,
    onTimeChange: (CreatureTimeOfDay?) -> Unit,
    onWeatherChange: (CreatureWeather?) -> Unit,
    onToggleExcludeSeason: (CreatureSeason) -> Unit,
    onToggleExcludeTime: (CreatureTimeOfDay) -> Unit,
    onToggleExcludeWeather: (CreatureWeather) -> Unit,
    onClearExclusions: () -> Unit,
    onToggleTarget: (String) -> Unit,
    onAddTargets: (List<String>) -> Unit,
    onRemoveTargets: (List<String>) -> Unit,
    onClearTargets: () -> Unit,
    onCompanionScopeChange: (CreatureCompanionScope) -> Unit,
    onPlanSortChange: (CreaturePlanSortMode) -> Unit,
    onToggleOnlyMissingCompanions: () -> Unit,
    onTogglePinPlan: (CreatureFarmingPlan) -> Unit,
    onClearPinnedPlans: () -> Unit,
    onToggleOwned: (String) -> Unit,
    onOpenCreature: (String) -> Unit,
    onJumpToStarsea: ((isletId: String, highlightCreatureId: String?) -> Unit)?,
    modifier: Modifier = Modifier,
) {
    val scheme = MaterialTheme.colorScheme
    val palette = MaaTheme.palette
    var excludeSheetOpen by remember { mutableStateOf(false) }
    var targetsExpanded by remember { mutableStateOf(false) }
    var expandedPlanIds by remember { mutableStateOf<Set<String>>(emptySet()) }

    val targetIdSet = remember(state.targetIds) { state.targetIds.toSet() }
    val pinnedIdSet = remember(state.pinnedPlans) { state.pinnedPlans.mapTo(HashSet()) { it.id } }
    val overflowTargetCount = remember(state.targetRegionGroups) {
        state.targetRegionGroups.sumOf { (it.items.size - DEFAULT_TARGET_PREVIEW_PER_REGION).coerceAtLeast(0) }
    }

    LazyColumn(
        modifier = modifier.fillMaxSize(),
        contentPadding = PaddingValues(
            horizontal = MaaDesignTokens.Spacing.md,
            vertical = MaaDesignTokens.Spacing.md,
        ),
        verticalArrangement = Arrangement.spacedBy(MaaDesignTokens.Spacing.md),
    ) {
        // 1. 捕捉目标管理与快捷导入卡
        item(key = "planner_targets") {
            MaaCard(title = stringResource(R.string.creature_wb_planner_targets_title)) {
                OutlinedTextField(
                    value = state.plannerQuery,
                    onValueChange = onQueryChange,
                    singleLine = true,
                    modifier = Modifier.fillMaxWidth(),
                    placeholder = { Text(stringResource(R.string.creature_wb_planner_search_placeholder)) },
                    leadingIcon = {
                        Icon(
                            imageVector = Icons.Outlined.Search,
                            contentDescription = null,
                        )
                    },
                    trailingIcon = if (state.plannerQuery.isNotEmpty()) {
                        {
                            IconButton(onClick = { onQueryChange("") }) {
                                Icon(
                                    imageVector = Icons.Outlined.Clear,
                                    contentDescription = stringResource(R.string.creature_wb_clear_search_cd),
                                )
                            }
                        }
                    } else {
                        null
                    },
                )

                FlowRow(
                    modifier = Modifier.fillMaxWidth(),
                    horizontalArrangement = Arrangement.spacedBy(8.dp),
                    verticalArrangement = Arrangement.spacedBy(8.dp),
                ) {
                    MaaOutlinedButton(
                        onClick = { onAddTargets(state.unownedIds) },
                        enabled = state.unownedIds.isNotEmpty(),
                        contentPadding = PaddingValues(horizontal = 10.dp, vertical = 6.dp),
                    ) {
                        Icon(Icons.Outlined.Add, contentDescription = null, modifier = Modifier.size(15.dp))
                        Spacer(Modifier.size(4.dp))
                        Text(
                            text = stringResource(R.string.creature_wb_planner_import_unowned_fmt, state.unownedIds.size),
                            style = MaterialTheme.typography.labelMedium,
                        )
                    }

                    if (state.plannerCondition.isActive) {
                        MaaOutlinedButton(
                            onClick = { onAddTargets(state.filteredUnownedIds) },
                            enabled = state.filteredUnownedIds.isNotEmpty(),
                            contentPadding = PaddingValues(horizontal = 10.dp, vertical = 6.dp),
                        ) {
                            Icon(Icons.Outlined.Add, contentDescription = null, modifier = Modifier.size(15.dp))
                            Spacer(Modifier.size(4.dp))
                            Text(
                                text = stringResource(
                                    R.string.creature_wb_planner_import_filtered_fmt,
                                    state.filteredUnownedIds.size,
                                ),
                                style = MaterialTheme.typography.labelMedium,
                            )
                        }
                    }

                    MaaOutlinedButton(
                        onClick = { onRemoveTargets(state.ownedTargetIds) },
                        enabled = state.ownedTargetIds.isNotEmpty(),
                        contentPadding = PaddingValues(horizontal = 10.dp, vertical = 6.dp),
                    ) {
                        Icon(Icons.Outlined.DeleteOutline, contentDescription = null, modifier = Modifier.size(15.dp))
                        Spacer(Modifier.size(4.dp))
                        Text(
                            text = stringResource(
                                R.string.creature_wb_planner_remove_owned_fmt,
                                state.ownedTargetIds.size,
                            ),
                            style = MaterialTheme.typography.labelMedium,
                        )
                    }

                    if (state.targetIds.isNotEmpty()) {
                        TextButton(onClick = onClearTargets) {
                            Text(
                                text = stringResource(R.string.creature_wb_planner_clear_targets),
                                color = scheme.error,
                            )
                        }
                    }
                }

                // 计划器物理环境条件过滤（独立于图鉴浏览页，保证出没池语义准确）
                Surface(
                    modifier = Modifier.fillMaxWidth(),
                    shape = RoundedCornerShape(10.dp),
                    color = scheme.surfaceContainerLowest,
                    border = BorderStroke(MaaDesignTokens.Separator.thickness, scheme.outlineVariant),
                ) {
                    Column(
                        modifier = Modifier
                            .fillMaxWidth()
                            .padding(10.dp),
                        verticalArrangement = Arrangement.spacedBy(8.dp),
                    ) {
                        Text(
                            text = stringResource(R.string.creature_wb_planner_env_title),
                            style = MaterialTheme.typography.labelMedium,
                            fontWeight = FontWeight.SemiBold,
                            color = scheme.onSurfaceVariant,
                        )
                        Row(
                            modifier = Modifier
                                .fillMaxWidth()
                                .horizontalScroll(rememberScrollState()),
                            horizontalArrangement = Arrangement.spacedBy(6.dp),
                        ) {
                            CreatureAreaFilter.entries.forEach { area ->
                                MaaChoiceChip(
                                    label = stringResource(CreatureDisplayFormatter.areaFilterLabelRes(area)),
                                    selected = state.plannerCondition.area == area,
                                    onClick = { onAreaChange(area) },
                                )
                            }
                        }
                        Row(
                            modifier = Modifier
                                .fillMaxWidth()
                                .horizontalScroll(rememberScrollState()),
                            horizontalArrangement = Arrangement.spacedBy(6.dp),
                        ) {
                            MaaChoiceChip(
                                label = stringResource(R.string.creature_wb_season_any),
                                selected = state.plannerCondition.season == null,
                                onClick = { onSeasonChange(null) },
                            )
                            CreatureSeason.entries.forEach { season ->
                                MaaChoiceChip(
                                    label = stringResource(CreatureDisplayFormatter.seasonLabelRes(season)),
                                    selected = state.plannerCondition.season == season,
                                    onClick = { onSeasonChange(season) },
                                )
                            }
                        }
                        FlowRow(
                            modifier = Modifier.fillMaxWidth(),
                            horizontalArrangement = Arrangement.spacedBy(6.dp),
                            verticalArrangement = Arrangement.spacedBy(6.dp),
                        ) {
                            MaaChoiceChip(
                                label = stringResource(R.string.creature_wb_time_any),
                                selected = state.plannerCondition.time == null,
                                onClick = { onTimeChange(null) },
                            )
                            CreatureTimeOfDay.entries.forEach { time ->
                                MaaChoiceChip(
                                    label = stringResource(CreatureDisplayFormatter.timeOfDayLabelRes(time)),
                                    selected = state.plannerCondition.time == time,
                                    onClick = { onTimeChange(time) },
                                )
                            }
                            MaaChoiceChip(
                                label = stringResource(R.string.creature_wb_weather_any),
                                selected = state.plannerCondition.weather == null,
                                onClick = { onWeatherChange(null) },
                            )
                            CreatureWeather.entries.forEach { weather ->
                                MaaChoiceChip(
                                    label = stringResource(CreatureDisplayFormatter.weatherEnumLabelRes(weather)),
                                    selected = state.plannerCondition.weather == weather,
                                    onClick = { onWeatherChange(weather) },
                                )
                            }
                            CreatureExcludeTriggerChip(
                                count = state.plannerCondition.exclusions.totalCount,
                                onClick = { excludeSheetOpen = true },
                            )
                        }

                        CreatureActiveExclusionsBar(
                            exclusions = state.plannerCondition.exclusions,
                            dimensions = CreatureExcludeState.ALL_DIMENSIONS,
                            onToggleSeason = onToggleExcludeSeason,
                            onToggleTime = onToggleExcludeTime,
                            onToggleWeather = onToggleExcludeWeather,
                            onClear = onClearExclusions,
                        )

                        if (state.targetIds.isNotEmpty()) {
                            val matchedMissing = state.matchedTargetIds.count { it !in state.collectedIds }
                            Text(
                                text = stringResource(
                                    R.string.creature_wb_planner_target_summary_fmt,
                                    state.matchedTargetIds.size,
                                    state.targetIds.size,
                                    matchedMissing,
                                ),
                                style = MaterialTheme.typography.labelSmall,
                                color = scheme.onSurfaceVariant,
                            )
                        }
                    }
                }

                // 已选目标按地区分组展示
                if (state.targetRegionGroups.isNotEmpty()) {
                    if (overflowTargetCount > 0) {
                        TextButton(
                            onClick = { targetsExpanded = !targetsExpanded },
                            contentPadding = PaddingValues(horizontal = 4.dp, vertical = 0.dp),
                        ) {
                            Text(
                                text = if (targetsExpanded) {
                                    stringResource(R.string.creature_wb_planner_collapse_targets)
                                } else {
                                    stringResource(R.string.creature_wb_planner_expand_targets_fmt, overflowTargetCount)
                                },
                                style = MaterialTheme.typography.labelMedium,
                            )
                        }
                    }

                    state.targetRegionGroups.forEach { group ->
                        val regionLabel = when (group.region) {
                            PlannerTargetRegion.HEXIA -> stringResource(R.string.creature_wb_area_hexia)
                            PlannerTargetRegion.TAFA -> stringResource(R.string.creature_wb_area_tafa)
                            PlannerTargetRegion.HOME -> stringResource(R.string.creature_wb_where_home)
                            PlannerTargetRegion.STARSEA -> stringResource(R.string.creature_wb_area_starsea)
                        }
                        val shownItems = if (targetsExpanded) {
                            group.items
                        } else {
                            group.items.take(DEFAULT_TARGET_PREVIEW_PER_REGION)
                        }
                        Column(verticalArrangement = Arrangement.spacedBy(6.dp)) {
                            Text(
                                text = "$regionLabel · ${group.items.size}",
                                style = MaterialTheme.typography.labelMedium,
                                fontWeight = FontWeight.SemiBold,
                                color = scheme.onSurfaceVariant,
                            )
                            FlowRow(
                                horizontalArrangement = Arrangement.spacedBy(6.dp),
                                verticalArrangement = Arrangement.spacedBy(6.dp),
                            ) {
                                shownItems.forEach { spec ->
                                    val displayName = CreatureDisplayFormatter.formatSpeciesName(spec, state.languageTag)
                                    val habitatText = CreatureDisplayFormatter.habitatLabelRes(spec.habitat)
                                        ?.let { stringResource(it) }
                                        ?: spec.habitat
                                    val chipShape = RoundedCornerShape(8.dp)
                                    Surface(
                                        shape = chipShape,
                                        color = scheme.primaryContainer.copy(alpha = 0.65f),
                                        border = BorderStroke(
                                            MaaDesignTokens.Separator.thickness,
                                            scheme.primary.copy(alpha = 0.45f),
                                        ),
                                    ) {
                                        Row(
                                            modifier = Modifier.padding(start = 6.dp, end = 4.dp, top = 4.dp, bottom = 4.dp),
                                            verticalAlignment = Alignment.CenterVertically,
                                            horizontalArrangement = Arrangement.spacedBy(5.dp),
                                        ) {
                                            Row(
                                                modifier = Modifier.maaClickable(shape = RoundedCornerShape(6.dp)) {
                                                    onOpenCreature(spec.id)
                                                },
                                                verticalAlignment = Alignment.CenterVertically,
                                                horizontalArrangement = Arrangement.spacedBy(5.dp),
                                            ) {
                                                HandbookItemIcon(
                                                    itemName = spec.name,
                                                    size = 20.dp,
                                                    locked = spec.id !in state.collectedIds,
                                                    contentDescription = displayName,
                                                    fallback = {
                                                        Box(
                                                            modifier = Modifier
                                                                .size(8.dp)
                                                                .clip(CircleShape)
                                                                .background(scheme.primary),
                                                        )
                                                    },
                                                )
                                                Text(
                                                    text = displayName,
                                                    style = MaterialTheme.typography.labelMedium,
                                                    fontWeight = FontWeight.SemiBold,
                                                    color = scheme.onPrimaryContainer,
                                                )
                                                Text(
                                                    text = habitatText,
                                                    style = MaterialTheme.typography.labelSmall,
                                                    color = scheme.onPrimaryContainer.copy(alpha = 0.78f),
                                                )
                                            }
                                            Surface(
                                                modifier = Modifier.maaClickable(shape = CircleShape) {
                                                    onToggleTarget(spec.id)
                                                },
                                                shape = CircleShape,
                                                color = scheme.surface.copy(alpha = 0.35f),
                                            ) {
                                                Icon(
                                                    imageVector = Icons.Outlined.Close,
                                                    contentDescription = stringResource(
                                                        R.string.creature_wb_remove_chip_cd,
                                                        displayName,
                                                    ),
                                                    tint = scheme.onPrimaryContainer,
                                                    modifier = Modifier
                                                        .padding(2.dp)
                                                        .size(13.dp),
                                                )
                                            }
                                        }
                                    }
                                }
                            }
                        }
                    }

                    if (state.hiddenTargetCount > 0) {
                        Text(
                            text = stringResource(R.string.creature_wb_planner_filtered_out_fmt, state.hiddenTargetCount),
                            style = MaterialTheme.typography.labelSmall,
                            color = scheme.onSurfaceVariant,
                        )
                    }
                } else {
                    Text(
                        text = if (state.targetIds.isNotEmpty()) {
                            stringResource(R.string.creature_wb_planner_no_filtered_targets_fmt, state.hiddenTargetCount)
                        } else {
                            stringResource(R.string.creature_wb_planner_no_targets)
                        },
                        style = MaterialTheme.typography.bodySmall,
                        color = scheme.onSurfaceVariant,
                    )
                }

                // 候选快选目标流
                if (state.plannerCandidates.isNotEmpty()) {
                    HorizontalDivider()
                    Text(
                        text = stringResource(R.string.creature_wb_planner_candidates_hint),
                        style = MaterialTheme.typography.labelSmall,
                        color = scheme.onSurfaceVariant,
                    )
                    FlowRow(
                        horizontalArrangement = Arrangement.spacedBy(6.dp),
                        verticalArrangement = Arrangement.spacedBy(6.dp),
                    ) {
                        state.plannerCandidates.forEach { spec ->
                            val selected = spec.id in targetIdSet
                            val displayName = CreatureDisplayFormatter.formatSpeciesName(spec, state.languageTag)
                            val habitatText = CreatureDisplayFormatter.habitatLabelRes(spec.habitat)
                                ?.let { stringResource(it) }
                                ?: spec.habitat
                            val chipShape = RoundedCornerShape(999.dp)
                            Surface(
                                modifier = Modifier.maaClickable(shape = chipShape) { onToggleTarget(spec.id) },
                                shape = chipShape,
                                color = if (selected) scheme.primaryContainer else scheme.surfaceContainerLowest,
                                border = BorderStroke(
                                    MaaDesignTokens.Separator.thickness,
                                    if (selected) scheme.primary else scheme.outlineVariant,
                                ),
                            ) {
                                Row(
                                    modifier = Modifier.padding(horizontal = 8.dp, vertical = 5.dp),
                                    verticalAlignment = Alignment.CenterVertically,
                                    horizontalArrangement = Arrangement.spacedBy(4.dp),
                                ) {
                                    HandbookItemIcon(
                                        itemName = spec.name,
                                        size = 18.dp,
                                        locked = spec.id !in state.collectedIds,
                                        contentDescription = displayName,
                                        fallback = {},
                                    )
                                    Text(
                                        text = displayName,
                                        style = MaterialTheme.typography.labelSmall,
                                        fontWeight = if (selected) FontWeight.SemiBold else FontWeight.Medium,
                                        color = if (selected) scheme.onPrimaryContainer else scheme.onSurface,
                                    )
                                    Text(
                                        text = "$habitatText ${CreatureDisplayFormatter.formatRankStars(spec.rank)}",
                                        style = MaterialTheme.typography.labelSmall,
                                        color = scheme.onSurfaceVariant,
                                    )
                                    Icon(
                                        imageVector = if (selected) Icons.Outlined.Check else Icons.Outlined.Add,
                                        contentDescription = null,
                                        tint = if (selected) scheme.primary else scheme.onSurfaceVariant,
                                        modifier = Modifier.size(13.dp),
                                    )
                                }
                            }
                        }
                    }
                }
            }
        }

        // 2. 伴生分析范围与排序选项卡
        item(key = "planner_options") {
            MaaCard(title = stringResource(R.string.creature_wb_planner_options_title)) {
                Row(
                    modifier = Modifier
                        .fillMaxWidth()
                        .horizontalScroll(rememberScrollState()),
                    horizontalArrangement = Arrangement.spacedBy(8.dp),
                ) {
                    MaaChoiceChip(
                        label = stringResource(R.string.creature_wb_scope_same_habitat),
                        selected = state.companionScope == CreatureCompanionScope.SAME_HABITAT,
                        onClick = { onCompanionScopeChange(CreatureCompanionScope.SAME_HABITAT) },
                    )
                    MaaChoiceChip(
                        label = stringResource(R.string.creature_wb_scope_all_kinds),
                        selected = state.companionScope == CreatureCompanionScope.ALL_KINDS,
                        onClick = { onCompanionScopeChange(CreatureCompanionScope.ALL_KINDS) },
                    )
                }
                Row(
                    modifier = Modifier
                        .fillMaxWidth()
                        .horizontalScroll(rememberScrollState()),
                    horizontalArrangement = Arrangement.spacedBy(6.dp),
                ) {
                    CreaturePlanSortMode.entries.forEach { mode ->
                        val labelRes = when (mode) {
                            CreaturePlanSortMode.COVERAGE -> R.string.creature_wb_plan_sort_coverage
                            CreaturePlanSortMode.MISSING -> R.string.creature_wb_plan_sort_missing
                            CreaturePlanSortMode.FOCUSED -> R.string.creature_wb_plan_sort_focused
                            CreaturePlanSortMode.RARE -> R.string.creature_wb_plan_sort_rare
                        }
                        MaaChoiceChip(
                            label = stringResource(labelRes),
                            selected = state.planSortMode == mode,
                            onClick = { onPlanSortChange(mode) },
                        )
                    }
                }
                Row(
                    modifier = Modifier.fillMaxWidth(),
                    verticalAlignment = Alignment.CenterVertically,
                ) {
                    Checkbox(
                        checked = state.onlyMissingCompanions,
                        onCheckedChange = { onToggleOnlyMissingCompanions() },
                    )
                    Text(
                        text = stringResource(R.string.creature_wb_planner_only_missing_companions),
                        style = MaterialTheme.typography.bodySmall,
                        color = scheme.onSurface,
                    )
                }
            }
        }

        // 3. 钉选方案对比区（最多 3 套）
        if (state.pinnedPlans.isNotEmpty()) {
            item(key = "planner_compare") {
                PinnedPlansComparisonCard(
                    state = state,
                    onTogglePinPlan = onTogglePinPlan,
                    onClearPinnedPlans = onClearPinnedPlans,
                    onOpenCreature = onOpenCreature,
                )
            }
        }

        // 4. 推荐刷取方案列表
        if (state.matchedTargetIds.isNotEmpty()) {
            item(key = "planner_results_header") {
                Text(
                    text = stringResource(R.string.creature_wb_planner_results_title_fmt, state.recommendedPlans.size),
                    style = MaterialTheme.typography.titleSmall,
                    fontWeight = FontWeight.SemiBold,
                    color = scheme.onSurface,
                )
            }

            if (state.recommendedPlans.isEmpty()) {
                item(key = "planner_no_plans") {
                    MaaEmptyState(
                        icon = Icons.Outlined.Explore,
                        title = stringResource(R.string.creature_wb_planner_no_plans_title),
                        hint = stringResource(R.string.creature_wb_planner_no_plans_hint),
                    )
                }
            } else {
                items(
                    items = state.recommendedPlans,
                    key = { it.id },
                ) { plan ->
                    val pinned = plan.id in pinnedIdSet
                    val expanded = plan.id in expandedPlanIds
                    RecommendedPlanCard(
                        plan = plan,
                        state = state,
                        pinned = pinned,
                        canPinMore = state.canPinMorePlans,
                        expandedCompanions = expanded,
                        onToggleExpandCompanions = {
                            expandedPlanIds = if (expanded) {
                                expandedPlanIds - plan.id
                            } else {
                                expandedPlanIds + plan.id
                            }
                        },
                        onTogglePin = { onTogglePinPlan(plan) },
                        onToggleOwned = onToggleOwned,
                        onOpenCreature = onOpenCreature,
                        onJumpToStarsea = onJumpToStarsea,
                        accentTone = palette.info,
                        warnTone = palette.warning,
                        violetTone = palette.violet,
                        neutralTone = palette.neutral,
                    )
                }
            }
        }
    }

    if (excludeSheetOpen) {
        CreatureExcludeFilterSheet(
            exclusions = state.plannerCondition.exclusions,
            dimensions = CreatureExcludeState.ALL_DIMENSIONS,
            isPlanner = true,
            onToggleSeason = onToggleExcludeSeason,
            onToggleTime = onToggleExcludeTime,
            onToggleWeather = onToggleExcludeWeather,
            onClear = onClearExclusions,
            onDismiss = { excludeSheetOpen = false },
        )
    }
}

@OptIn(ExperimentalLayoutApi::class)
@Composable
private fun PinnedPlansComparisonCard(
    state: CreatureWorkbenchUiState,
    onTogglePinPlan: (CreatureFarmingPlan) -> Unit,
    onClearPinnedPlans: () -> Unit,
    onOpenCreature: (String) -> Unit,
) {
    val scheme = MaterialTheme.colorScheme
    val palette = MaaTheme.palette
    val comparison = state.planComparison

    MaaCard(
        title = stringResource(
            R.string.creature_wb_compare_title_fmt,
            state.pinnedPlans.size,
            CreaturePlannerEngine.MAX_PINNED_PLANS,
        ),
        trailing = {
            TextButton(onClick = onClearPinnedPlans) {
                Text(text = stringResource(R.string.creature_wb_compare_clear))
            }
        },
    ) {
        Row(
            verticalAlignment = Alignment.CenterVertically,
            horizontalArrangement = Arrangement.spacedBy(6.dp),
        ) {
            Icon(
                imageVector = Icons.Outlined.CompareArrows,
                contentDescription = null,
                tint = scheme.primary,
                modifier = Modifier.size(16.dp),
            )
            Text(
                text = if (state.pinnedPlans.size < 2) {
                    stringResource(R.string.creature_wb_compare_need_more)
                } else {
                    stringResource(R.string.creature_wb_compare_shared_fmt, comparison.sharedIds.size)
                },
                style = MaterialTheme.typography.bodySmall,
                color = scheme.onSurfaceVariant,
            )
        }

        Column(verticalArrangement = Arrangement.spacedBy(10.dp)) {
            state.pinnedPlans.forEach { plan ->
                val uniqueIds = comparison.uniqueIdsByPlan[plan.id].orEmpty()
                val title = formatPlanTitle(plan, state.starseaCatalog, state.languageTag)
                val conds = formatPlanConditions(plan)
                Surface(
                    modifier = Modifier.fillMaxWidth(),
                    shape = RoundedCornerShape(10.dp),
                    color = scheme.surfaceContainerLowest,
                    border = BorderStroke(MaaDesignTokens.Separator.thickness, scheme.outlineVariant),
                ) {
                    Column(
                        modifier = Modifier
                            .fillMaxWidth()
                            .padding(10.dp),
                        verticalArrangement = Arrangement.spacedBy(8.dp),
                    ) {
                        Row(
                            modifier = Modifier.fillMaxWidth(),
                            verticalAlignment = Alignment.Top,
                            horizontalArrangement = Arrangement.SpaceBetween,
                        ) {
                            Column(modifier = Modifier.weight(1f)) {
                                Text(
                                    text = title,
                                    style = MaterialTheme.typography.titleSmall,
                                    fontWeight = FontWeight.Bold,
                                )
                                Text(
                                    text = conds.joinToString(" · "),
                                    style = MaterialTheme.typography.labelSmall,
                                    color = scheme.onSurfaceVariant,
                                )
                            }
                            TextButton(
                                onClick = { onTogglePinPlan(plan) },
                                contentPadding = PaddingValues(horizontal = 8.dp, vertical = 2.dp),
                            ) {
                                Text(
                                    text = stringResource(R.string.creature_wb_compare_remove),
                                    style = MaterialTheme.typography.labelSmall,
                                )
                            }
                        }

                        val canHighlight = state.pinnedPlans.size >= 2
                        FlowRow(
                            horizontalArrangement = Arrangement.spacedBy(6.dp),
                            verticalArrangement = Arrangement.spacedBy(6.dp),
                        ) {
                            CompareMetricBox(
                                label = stringResource(R.string.creature_wb_compare_metric_targets),
                                value = "${plan.coveredTargetIds.size}/${maxOf(state.matchedTargetIds.size, plan.coveredTargetIds.size)}",
                                highlight = canHighlight &&
                                    plan.coveredTargetIds.isNotEmpty() &&
                                    plan.coveredTargetIds.size == comparison.bestCoveredCount,
                            )
                            CompareMetricBox(
                                label = stringResource(R.string.creature_wb_compare_metric_pool),
                                value = plan.totalCount.toString(),
                                highlight = canHighlight && plan.totalCount == comparison.smallestPoolCount,
                            )
                            CompareMetricBox(
                                label = stringResource(R.string.creature_wb_compare_metric_missing),
                                value = plan.companionMissingCount.toString(),
                                highlight = canHighlight &&
                                    plan.companionMissingCount > 0 &&
                                    plan.companionMissingCount == comparison.bestCompanionMissingCount,
                            )
                            CompareMetricBox(
                                label = stringResource(R.string.creature_wb_compare_metric_rare),
                                value = plan.companionRareCount.toString(),
                                highlight = canHighlight &&
                                    plan.companionRareCount > 0 &&
                                    plan.companionRareCount == comparison.bestCompanionRareCount,
                            )
                            CompareMetricBox(
                                label = stringResource(R.string.creature_wb_compare_metric_price),
                                value = stringResource(R.string.creature_wb_coins_fmt, plan.avgPrice),
                                highlight = canHighlight &&
                                    plan.avgPrice > 0 &&
                                    plan.avgPrice == comparison.bestAvgPrice,
                            )
                        }

                        if (canHighlight) {
                            Text(
                                text = stringResource(R.string.creature_wb_compare_unique_fmt, uniqueIds.size),
                                style = MaterialTheme.typography.labelSmall,
                                color = scheme.onSurfaceVariant,
                            )
                            if (uniqueIds.isNotEmpty()) {
                                FlowRow(
                                    horizontalArrangement = Arrangement.spacedBy(5.dp),
                                    verticalArrangement = Arrangement.spacedBy(5.dp),
                                ) {
                                    uniqueIds.take(8).forEach { cid ->
                                        val spec = state.catalog.byId[cid] ?: return@forEach
                                        val name = CreatureDisplayFormatter.formatSpeciesName(spec, state.languageTag)
                                        val uncollected = cid !in state.collectedIds
                                        MaaToneBadge(
                                            text = if (spec.rank >= 3) "$name ★" else name,
                                            tone = if (uncollected) palette.warning else palette.neutral,
                                            modifier = Modifier.maaClickable(shape = RoundedCornerShape(6.dp)) {
                                                onOpenCreature(cid)
                                            },
                                        )
                                    }
                                    if (uniqueIds.size > 8) {
                                        Text(
                                            text = "+${uniqueIds.size - 8}",
                                            style = MaterialTheme.typography.labelSmall,
                                            color = scheme.onSurfaceVariant,
                                            modifier = Modifier.align(Alignment.CenterVertically),
                                        )
                                    }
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
private fun CompareMetricBox(
    label: String,
    value: String,
    highlight: Boolean,
) {
    val scheme = MaterialTheme.colorScheme
    Surface(
        shape = RoundedCornerShape(8.dp),
        color = if (highlight) scheme.primaryContainer.copy(alpha = 0.72f) else scheme.surfaceVariant.copy(alpha = 0.45f),
        border = BorderStroke(
            MaaDesignTokens.Separator.thickness,
            if (highlight) scheme.primary.copy(alpha = 0.55f) else scheme.outlineVariant,
        ),
    ) {
        Column(
            modifier = Modifier.padding(horizontal = 8.dp, vertical = 5.dp),
            verticalArrangement = Arrangement.spacedBy(2.dp),
        ) {
            Text(
                text = label,
                style = MaterialTheme.typography.labelSmall,
                color = scheme.onSurfaceVariant,
            )
            Text(
                text = value,
                style = MaterialTheme.typography.labelMedium.copy(
                    fontWeight = FontWeight.Bold,
                    fontFeatureSettings = "tnum",
                ),
                color = if (highlight) scheme.onPrimaryContainer else scheme.onSurface,
            )
        }
    }
}

@OptIn(ExperimentalLayoutApi::class)
@Composable
private fun RecommendedPlanCard(
    plan: CreatureFarmingPlan,
    state: CreatureWorkbenchUiState,
    pinned: Boolean,
    canPinMore: Boolean,
    expandedCompanions: Boolean,
    onToggleExpandCompanions: () -> Unit,
    onTogglePin: () -> Unit,
    onToggleOwned: (String) -> Unit,
    onOpenCreature: (String) -> Unit,
    onJumpToStarsea: ((isletId: String, highlightCreatureId: String?) -> Unit)?,
    accentTone: MaaTone,
    warnTone: MaaTone,
    violetTone: MaaTone,
    neutralTone: MaaTone,
) {
    val scheme = MaterialTheme.colorScheme
    val palette = MaaTheme.palette
    val title = formatPlanTitle(plan, state.starseaCatalog, state.languageTag)
    val conditions = formatPlanConditions(plan)
    val targetPct = (plan.targetHitRatio * 100.0).roundToInt()

    val companions = remember(plan.companionIds, state.catalog, state.collectedIds, state.onlyMissingCompanions) {
        plan.companionIds
            .mapNotNull { state.catalog.byId[it] }
            .filter { !state.onlyMissingCompanions || it.id !in state.collectedIds }
    }
    val visibleCompanions = if (expandedCompanions) companions else companions.take(DEFAULT_COMPANION_PREVIEW)

    MaaCard {
        Row(
            modifier = Modifier.fillMaxWidth(),
            verticalAlignment = Alignment.Top,
            horizontalArrangement = Arrangement.SpaceBetween,
        ) {
            Column(
                modifier = Modifier.weight(1f),
                verticalArrangement = Arrangement.spacedBy(4.dp),
            ) {
                Text(
                    text = title,
                    style = MaterialTheme.typography.titleSmall,
                    fontWeight = FontWeight.Bold,
                )
                FlowRow(
                    horizontalArrangement = Arrangement.spacedBy(5.dp),
                    verticalArrangement = Arrangement.spacedBy(5.dp),
                ) {
                    conditions.forEach { cond ->
                        MaaToneBadge(text = cond, tone = neutralTone)
                    }
                }
            }
        }

        FlowRow(
            horizontalArrangement = Arrangement.spacedBy(6.dp),
            verticalArrangement = Arrangement.spacedBy(6.dp),
        ) {
            if (plan.isletId != null && onJumpToStarsea != null) {
                MaaOutlinedButton(
                    onClick = { onJumpToStarsea(plan.isletId, plan.coveredTargetIds.firstOrNull()) },
                    contentPadding = PaddingValues(horizontal = 10.dp, vertical = 5.dp),
                ) {
                    Icon(Icons.Outlined.Explore, contentDescription = null, modifier = Modifier.size(14.dp))
                    Spacer(Modifier.size(4.dp))
                    Text(
                        text = stringResource(R.string.creature_wb_jump_starsea),
                        style = MaterialTheme.typography.labelMedium,
                    )
                }
            }

            MaaOutlinedButton(
                onClick = onTogglePin,
                enabled = pinned || canPinMore,
                contentPadding = PaddingValues(horizontal = 10.dp, vertical = 5.dp),
            ) {
                Icon(Icons.Outlined.PushPin, contentDescription = null, modifier = Modifier.size(14.dp))
                Spacer(Modifier.size(4.dp))
                Text(
                    text = stringResource(
                        if (pinned) R.string.creature_wb_pinned_to_compare
                        else if (!canPinMore) R.string.creature_wb_compare_limit_reached
                        else R.string.creature_wb_pin_to_compare,
                    ),
                    style = MaterialTheme.typography.labelMedium,
                )
            }
        }

        FlowRow(
            horizontalArrangement = Arrangement.spacedBy(6.dp),
            verticalArrangement = Arrangement.spacedBy(6.dp),
        ) {
            MaaToneBadge(
                text = stringResource(
                    R.string.creature_wb_plan_hit_targets_fmt,
                    plan.coveredTargetIds.size,
                    state.matchedTargetIds.size,
                ),
                tone = accentTone,
            )
            MaaToneBadge(
                text = if (targetPct > 0) {
                    stringResource(R.string.creature_wb_plan_pool_with_pct_fmt, plan.totalCount, targetPct)
                } else {
                    stringResource(R.string.creature_wb_plan_pool_fmt, plan.totalCount)
                },
                tone = neutralTone,
            )
            MaaToneBadge(
                text = stringResource(R.string.creature_wb_plan_companion_missing_fmt, plan.companionMissingCount),
                tone = warnTone,
            )
            MaaToneBadge(
                text = stringResource(R.string.creature_wb_plan_companion_rare_fmt, plan.companionRareCount),
                tone = violetTone,
            )
            MaaToneBadge(
                text = stringResource(R.string.creature_wb_plan_avg_price_fmt, plan.avgPrice),
                tone = neutralTone,
            )
        }

        // 命中目标标签
        FlowRow(
            horizontalArrangement = Arrangement.spacedBy(6.dp),
            verticalArrangement = Arrangement.spacedBy(6.dp),
        ) {
            plan.coveredTargetIds.forEach { cid ->
                val spec = state.catalog.byId[cid] ?: return@forEach
                val owned = cid in state.collectedIds
                val name = CreatureDisplayFormatter.formatSpeciesName(spec, state.languageTag)
                Surface(
                    modifier = Modifier.maaClickable(shape = RoundedCornerShape(8.dp)) { onOpenCreature(cid) },
                    shape = RoundedCornerShape(8.dp),
                    color = scheme.primaryContainer.copy(alpha = 0.65f),
                    border = BorderStroke(MaaDesignTokens.Separator.thickness, scheme.primary.copy(alpha = 0.4f)),
                ) {
                    Row(
                        modifier = Modifier.padding(horizontal = 8.dp, vertical = 4.dp),
                        verticalAlignment = Alignment.CenterVertically,
                        horizontalArrangement = Arrangement.spacedBy(4.dp),
                    ) {
                        HandbookItemIcon(
                            itemName = spec.name,
                            size = 18.dp,
                            locked = !owned,
                            contentDescription = name,
                            fallback = {},
                        )
                        Text(
                            text = if (owned) "$name ✓" else name,
                            style = MaterialTheme.typography.labelMedium,
                            fontWeight = FontWeight.SemiBold,
                            color = scheme.onPrimaryContainer,
                        )
                    }
                }
            }
        }

        HorizontalDivider()

        Text(
            text = stringResource(R.string.creature_wb_plan_companions_heading_fmt, companions.size),
            style = MaterialTheme.typography.labelMedium,
            fontWeight = FontWeight.SemiBold,
            color = scheme.onSurfaceVariant,
        )

        if (companions.isEmpty()) {
            Text(
                text = stringResource(R.string.creature_wb_plan_no_companions),
                style = MaterialTheme.typography.bodySmall,
                color = scheme.onSurfaceVariant,
            )
        } else {
            FlowRow(
                horizontalArrangement = Arrangement.spacedBy(6.dp),
                verticalArrangement = Arrangement.spacedBy(6.dp),
            ) {
                visibleCompanions.forEach { spec ->
                    val owned = spec.id in state.collectedIds
                    val name = CreatureDisplayFormatter.formatSpeciesName(spec, state.languageTag)
                    Surface(
                        shape = RoundedCornerShape(8.dp),
                        color = if (!owned) {
                            scheme.surfaceContainerLowest
                        } else {
                            scheme.surfaceVariant.copy(alpha = 0.45f)
                        },
                        border = BorderStroke(
                            MaaDesignTokens.Separator.thickness,
                            if (!owned) scheme.primary.copy(alpha = 0.35f) else scheme.outlineVariant,
                        ),
                    ) {
                        Row(
                            modifier = Modifier.padding(horizontal = 6.dp, vertical = 4.dp),
                            verticalAlignment = Alignment.CenterVertically,
                            horizontalArrangement = Arrangement.spacedBy(5.dp),
                        ) {
                            // 点图标直切收集态 (#1902)
                            Box(
                                modifier = Modifier
                                    .clip(RoundedCornerShape(6.dp))
                                    .maaClickable(shape = RoundedCornerShape(6.dp)) { onToggleOwned(spec.id) }
                                    .padding(2.dp),
                            ) {
                                HandbookItemIcon(
                                    itemName = spec.name,
                                    size = 20.dp,
                                    locked = !owned,
                                    contentDescription = stringResource(R.string.creature_wb_toggle_collected_cd, name),
                                    fallback = {
                                        Box(
                                            modifier = Modifier
                                                .size(10.dp)
                                                .clip(CircleShape)
                                                .background(if (owned) palette.success.content else scheme.outline),
                                        )
                                    },
                                )
                            }
                            Row(
                                modifier = Modifier.maaClickable(shape = RoundedCornerShape(6.dp)) {
                                    onOpenCreature(spec.id)
                                },
                                verticalAlignment = Alignment.CenterVertically,
                                horizontalArrangement = Arrangement.spacedBy(3.dp),
                            ) {
                                Text(
                                    text = name,
                                    style = MaterialTheme.typography.labelSmall,
                                    fontWeight = if (!owned) FontWeight.Medium else FontWeight.Normal,
                                    color = if (!owned) scheme.onSurface else scheme.onSurfaceVariant,
                                    maxLines = 1,
                                    overflow = TextOverflow.Ellipsis,
                                )
                                Text(
                                    text = CreatureDisplayFormatter.formatRankStars(spec.rank),
                                    style = MaterialTheme.typography.labelSmall,
                                    color = palette.warning.content,
                                )
                            }
                        }
                    }
                }
            }

            if (companions.size > DEFAULT_COMPANION_PREVIEW) {
                TextButton(
                    onClick = onToggleExpandCompanions,
                    contentPadding = PaddingValues(horizontal = 4.dp, vertical = 0.dp),
                ) {
                    Text(
                        text = if (expandedCompanions) {
                            stringResource(R.string.creature_wb_plan_collapse_companions)
                        } else {
                            stringResource(
                                R.string.creature_wb_plan_expand_companions_fmt,
                                companions.size - DEFAULT_COMPANION_PREVIEW,
                            )
                        },
                        style = MaterialTheme.typography.labelMedium,
                    )
                }
            }
        }
    }
}

@Composable
private fun formatPlanTitle(
    plan: CreatureFarmingPlan,
    starseaCatalog: StarseaCatalog?,
    languageTag: String,
): String {
    val scopePart = when {
        !plan.habitat.isNullOrBlank() -> CreatureDisplayFormatter.habitatLabelRes(plan.habitat)
            ?.let { stringResource(it) }
            ?: plan.habitat
        plan.kind != null -> stringResource(CreatureDisplayFormatter.kindLabelRes(plan.kind))
        else -> stringResource(R.string.creature_wb_habitat_all)
    }
    if (!plan.isletId.isNullOrBlank()) {
        val isletName = starseaCatalog?.isletById?.get(plan.isletId)?.displayName(languageTag) ?: plan.isletId
        return "${stringResource(R.string.creature_wb_area_starsea)} · $isletName · $scopePart"
    }
    val areaText = if (plan.area == CreatureAreaFilter.STARSEA && plan.starseaScope != CreatureStarseaScope.ANY) {
        stringResource(CreatureDisplayFormatter.starseaScopeLabelRes(plan.starseaScope))
    } else {
        stringResource(CreatureDisplayFormatter.areaFilterLabelRes(plan.area))
    }
    return "$areaText · $scopePart"
}

@Composable
private fun formatPlanConditions(plan: CreatureFarmingPlan): List<String> {
    val context = LocalContext.current
    val seasonText = if (plan.seasons.isEmpty()) {
        context.getString(R.string.creature_wb_season_year_round)
    } else {
        plan.seasons.joinToString(" / ") { context.getString(CreatureDisplayFormatter.seasonLabelRes(it)) }
    }
    val timeText = if (plan.times.isEmpty()) {
        context.getString(R.string.creature_wb_time_all_day)
    } else {
        plan.times.joinToString(" / ") { context.getString(CreatureDisplayFormatter.timeOfDayLabelRes(it)) }
    }
    val weatherText = if (plan.weathers.isEmpty()) {
        context.getString(R.string.creature_wb_weather_any)
    } else {
        plan.weathers.joinToString(" / ") { context.getString(CreatureDisplayFormatter.weatherEnumLabelRes(it)) }
    }
    return listOf(seasonText, timeText, weatherText)
}
