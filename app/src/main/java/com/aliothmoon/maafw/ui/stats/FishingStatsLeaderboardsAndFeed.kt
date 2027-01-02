package com.aliothmoon.maafw.ui.stats

import androidx.compose.foundation.BorderStroke
import androidx.compose.foundation.background
import androidx.compose.foundation.border
import androidx.compose.foundation.horizontalScroll
import androidx.compose.foundation.layout.Arrangement
import androidx.compose.foundation.layout.Box
import androidx.compose.foundation.layout.Column
import androidx.compose.foundation.layout.ExperimentalLayoutApi
import androidx.compose.foundation.layout.FlowRow
import androidx.compose.foundation.layout.PaddingValues
import androidx.compose.foundation.layout.Row
import androidx.compose.foundation.layout.fillMaxHeight
import androidx.compose.foundation.layout.fillMaxWidth
import androidx.compose.foundation.layout.height
import androidx.compose.foundation.layout.padding
import androidx.compose.foundation.layout.size
import androidx.compose.foundation.rememberScrollState
import androidx.compose.foundation.shape.CircleShape
import androidx.compose.foundation.shape.RoundedCornerShape
import androidx.compose.material.icons.Icons
import androidx.compose.material.icons.outlined.AutoAwesome
import androidx.compose.material3.Icon
import androidx.compose.material3.MaterialTheme
import androidx.compose.material3.Surface
import androidx.compose.material3.Text
import androidx.compose.material3.TextButton
import androidx.compose.runtime.Composable
import androidx.compose.runtime.remember
import androidx.compose.ui.Alignment
import androidx.compose.ui.Modifier
import androidx.compose.ui.draw.clip
import androidx.compose.ui.platform.LocalContext
import androidx.compose.ui.res.stringResource
import androidx.compose.ui.text.font.FontWeight
import androidx.compose.ui.text.style.TextOverflow
import androidx.compose.ui.unit.dp
import androidx.compose.ui.unit.sp
import com.aliothmoon.maafw.R
import com.aliothmoon.maafw.stats.FishHabitatFilterEngine
import com.aliothmoon.maafw.stats.FishLocationFilterState
import com.aliothmoon.maafw.stats.FishProfitEstimator
import com.aliothmoon.maafw.stats.FishProfitOptions
import com.aliothmoon.maafw.stats.FishRarity
import com.aliothmoon.maafw.stats.FishRarityCatalog
import com.aliothmoon.maafw.stats.FishingLedgerSnapshot
import com.aliothmoon.maafw.stats.FishingSessionRecord
import com.aliothmoon.maafw.stats.SpeciesStatItem
import com.aliothmoon.maafw.theme.MaaDesignTokens
import com.aliothmoon.maafw.theme.MaaIcons
import com.aliothmoon.maafw.theme.MaaTheme
import com.aliothmoon.maafw.ui.components.MaaCard
import com.aliothmoon.maafw.ui.components.MaaChoiceChip
import com.aliothmoon.maafw.ui.components.MaaEmptyState
import com.aliothmoon.maafw.ui.components.MaaOutlinedButton
import com.aliothmoon.maafw.ui.components.maaClickable
import com.aliothmoon.maafw.ui.handbook.HandbookItemIcon
import com.aliothmoon.maafw.ui.stats.charts.EatDiagnosticsAdviceBanner
import com.aliothmoon.maafw.ui.stats.charts.FishPriceInfoButton
import com.aliothmoon.maafw.ui.stats.charts.RadiantNormalSplitBar

@Composable
internal fun SpeciesLeaderboardCard(
    snapshot: FishingLedgerSnapshot,
    activeTab: SpeciesFilterTab,
    selectedSpecies: String?,
    expanded: Boolean,
    onSelectTab: (SpeciesFilterTab) -> Unit,
    onInspectSpecies: (String) -> Unit,
    onToggleExpand: () -> Unit,
    locationFilter: FishLocationFilterState = FishLocationFilterState.DEFAULT,
) {
    val scheme = MaterialTheme.colorScheme
    val style = MaaTheme.style
    val radiantTone = radiantTone()
    val harvestCatalog = rememberHarvestCatalog()

    val locationFiltered = remember(snapshot.speciesBreakdown, locationFilter, harvestCatalog) {
        FishHabitatFilterEngine.filterSpecies(snapshot.speciesBreakdown, locationFilter, harvestCatalog)
    }
    val allRanked = remember(locationFiltered) {
        locationFiltered.sortedWith(
            compareBy<SpeciesStatItem> { it.rarity.sortRank }
                .thenByDescending { it.count }
                .thenByDescending { it.radiantCount }
                .thenBy { it.name },
        )
    }
    val tabCounts = remember(allRanked) {
        mapOf(
            SpeciesFilterTab.ALL to allRanked.size,
            SpeciesFilterTab.GOLD to allRanked.count { it.rarity == FishRarity.GOLD },
            SpeciesFilterTab.PURPLE to allRanked.count { it.rarity == FishRarity.PURPLE },
            SpeciesFilterTab.NORMAL to allRanked.count { it.rarity == FishRarity.NORMAL },
            SpeciesFilterTab.RADIANT to allRanked.count { it.radiantCount > 0 },
        )
    }
    val filtered = remember(allRanked, activeTab) {
        when (activeTab) {
            SpeciesFilterTab.ALL -> allRanked
            SpeciesFilterTab.GOLD -> allRanked.filter { it.rarity == FishRarity.GOLD }
            SpeciesFilterTab.PURPLE -> allRanked.filter { it.rarity == FishRarity.PURPLE }
            SpeciesFilterTab.NORMAL -> allRanked.filter { it.rarity == FishRarity.NORMAL }
            SpeciesFilterTab.RADIANT -> allRanked.filter { it.radiantCount > 0 }
        }
    }
    val visible = remember(filtered, expanded) {
        if (expanded || filtered.size <= INITIAL_SPECIES_LIMIT) filtered else filtered.take(INITIAL_SPECIES_LIMIT)
    }

    MaaCard(title = stringResource(R.string.fishing_stats_species_title)) {
        Text(
            text = stringResource(R.string.fishing_stats_species_tap_hint),
            style = MaterialTheme.typography.bodySmall,
            color = scheme.onSurfaceVariant,
        )
        RadiantNormalSplitBar(
            totalCatches = snapshot.totalCatches,
            radiantCatches = snapshot.radiantCatches,
        )
        Row(
            modifier = Modifier
                .fillMaxWidth()
                .horizontalScroll(rememberScrollState()),
            horizontalArrangement = Arrangement.spacedBy(MaaDesignTokens.Spacing.xs),
        ) {
            SpeciesFilterTab.entries.forEach { tab ->
                val count = tabCounts[tab] ?: 0
                val label = "${stringResource(tab.labelRes)} ($count)"
                MaaChoiceChip(
                    label = label,
                    selected = activeTab == tab,
                    onClick = { onSelectTab(tab) },
                )
            }
        }

        if (filtered.isEmpty()) {
            Text(
                text = stringResource(R.string.fishing_stats_species_empty),
                style = MaterialTheme.typography.bodySmall,
                color = scheme.onSurfaceVariant,
                modifier = Modifier.padding(vertical = MaaDesignTokens.Spacing.sm),
            )
        } else {
            Column(verticalArrangement = Arrangement.spacedBy(MaaDesignTokens.Spacing.xs)) {
                visible.forEach { item ->
                    val isSelected = selectedSpecies == item.name
                    val tone = rarityTone(item.rarity)
                    val rowShape = RoundedCornerShape(style.radii.inner)
                    val iconShape = RoundedCornerShape(8.dp)
                    Surface(
                        modifier = Modifier
                            .fillMaxWidth()
                            .maaClickable(shape = rowShape, onClick = { onInspectSpecies(item.name) }),
                        shape = rowShape,
                        color = if (isSelected) {
                            scheme.primaryContainer.copy(alpha = 0.6f)
                        } else {
                            innerTileContainerColor()
                        },
                        border = if (isSelected) {
                            BorderStroke(MaaDesignTokens.Border.selected, scheme.primary)
                        } else {
                            innerTileBorder()
                        },
                    ) {
                        Row(
                            modifier = Modifier
                                .fillMaxWidth()
                                .padding(
                                    horizontal = MaaDesignTokens.Spacing.md,
                                    vertical = MaaDesignTokens.Spacing.sm,
                                ),
                            verticalAlignment = Alignment.CenterVertically,
                            horizontalArrangement = Arrangement.spacedBy(MaaDesignTokens.Spacing.sm),
                        ) {
                            Box(
                                modifier = Modifier
                                    .size(40.dp)
                                    .clip(iconShape)
                                    .background(tone.container.copy(alpha = 0.45f))
                                    .border(
                                        width = MaaDesignTokens.Separator.thickness,
                                        color = tone.content.copy(alpha = 0.45f),
                                        shape = iconShape,
                                    ),
                                contentAlignment = Alignment.Center,
                            ) {
                                HandbookItemIcon(
                                    itemName = item.name,
                                    size = 36.dp,
                                    contentDescription = item.name,
                                    fallback = { RarityMiniPill(rarity = item.rarity, tone = tone) },
                                )
                            }
                            Column(
                                modifier = Modifier.weight(1f),
                                verticalArrangement = Arrangement.spacedBy(3.dp),
                            ) {
                                Row(
                                    verticalAlignment = Alignment.CenterVertically,
                                    horizontalArrangement = Arrangement.spacedBy(MaaDesignTokens.Spacing.xs),
                                ) {
                                    RarityMiniPill(rarity = item.rarity, tone = tone)
                                    Text(
                                        text = item.name,
                                        style = MaterialTheme.typography.bodyMedium,
                                        fontWeight = FontWeight.SemiBold,
                                        color = scheme.primary,
                                        maxLines = 1,
                                        overflow = TextOverflow.Ellipsis,
                                        modifier = Modifier.weight(1f, fill = false),
                                    )
                                    FishPriceInfoButton(onClick = { onInspectSpecies(item.name) })
                                    if (item.radiantCount > 0) {
                                        Row(
                                            modifier = Modifier
                                                .clip(RoundedCornerShape(4.dp))
                                                .background(radiantTone.container)
                                                .padding(horizontal = 5.dp, vertical = 1.dp),
                                            verticalAlignment = Alignment.CenterVertically,
                                            horizontalArrangement = Arrangement.spacedBy(2.dp),
                                        ) {
                                            Icon(
                                                imageVector = Icons.Outlined.AutoAwesome,
                                                contentDescription = null,
                                                tint = radiantTone.content,
                                                modifier = Modifier.size(11.dp),
                                            )
                                            Text(
                                                text = "${stringResource(R.string.fishing_stats_radiant_label)}×${item.radiantCount}",
                                                style = MaterialTheme.typography.labelSmall.copy(
                                                    fontSize = 10.sp,
                                                    fontFeatureSettings = "tnum",
                                                ),
                                                fontWeight = FontWeight.SemiBold,
                                                color = radiantTone.content,
                                            )
                                        }
                                    }
                                }
                                Box(
                                    modifier = Modifier
                                        .fillMaxWidth()
                                        .height(3.dp)
                                        .clip(CircleShape)
                                        .background(scheme.surfaceVariant),
                                ) {
                                    val barFraction = (item.sharePct / 100.0).toFloat().coerceIn(0.03f, 1f)
                                    Box(
                                        modifier = Modifier
                                            .fillMaxWidth(barFraction)
                                            .fillMaxHeight()
                                            .clip(CircleShape)
                                            .background(tone.content.copy(alpha = 0.85f)),
                                    )
                                }
                            }
                            Column(horizontalAlignment = Alignment.End) {
                                Text(
                                    text = "×${item.count}",
                                    style = MaterialTheme.typography.titleSmall.copy(fontFeatureSettings = "tnum"),
                                    fontWeight = FontWeight.Bold,
                                    color = scheme.onSurface,
                                )
                                Text(
                                    text = "${formatRate1(item.sharePct)}%",
                                    style = MaterialTheme.typography.labelSmall.copy(fontFeatureSettings = "tnum"),
                                    color = scheme.onSurfaceVariant,
                                )
                            }
                        }
                    }
                }
            }

            if (filtered.size > INITIAL_SPECIES_LIMIT) {
                MaaOutlinedButton(
                    onClick = onToggleExpand,
                    modifier = Modifier.fillMaxWidth(),
                ) {
                    Text(
                        text = if (expanded) {
                            stringResource(R.string.fishing_stats_species_collapse)
                        } else {
                            stringResource(R.string.fishing_stats_species_expand, filtered.size)
                        },
                    )
                }
            }
        }
    }
}

@Composable
internal fun SessionsFeedCard(
    sessions: List<FishingSessionRecord>,
    dayHeaderKey: String?,
    isSessionRange: Boolean,
    selectedSessionId: String?,
    clearableDayKey: String?,
    hasFilters: Boolean,
    expanded: Boolean,
    profitEstimator: FishProfitEstimator,
    profitOptions: FishProfitOptions,
    onToggleExpand: () -> Unit,
    onRequestDeleteDay: (String) -> Unit,
    onSelectSession: (FishingSessionRecord) -> Unit,
    onInspectSpecies: (String) -> Unit,
    onResetFilters: () -> Unit,
) {
    val title = when {
        isSessionRange -> stringResource(R.string.fishing_stats_sessions_switch_title, sessions.size)
        dayHeaderKey != null -> stringResource(R.string.fishing_stats_sessions_day_title, dayHeaderKey)
        else -> stringResource(R.string.fishing_stats_sessions_title)
    }
    val visible = remember(sessions, expanded) {
        if (expanded || sessions.size <= INITIAL_SESSIONS_LIMIT) sessions else sessions.take(INITIAL_SESSIONS_LIMIT)
    }

    MaaCard(
        title = title,
        trailing = clearableDayKey?.let { dayKey ->
            {
                TextButton(
                    onClick = { onRequestDeleteDay(dayKey) },
                    contentPadding = PaddingValues(horizontal = MaaDesignTokens.Spacing.sm, vertical = 0.dp),
                ) {
                    Text(
                        text = stringResource(R.string.fishing_stats_clear_day),
                        color = MaterialTheme.colorScheme.error,
                        style = MaterialTheme.typography.labelMedium,
                    )
                }
            }
        },
    ) {
        if (sessions.isEmpty()) {
            MaaEmptyState(
                icon = MaaIcons.History,
                title = stringResource(R.string.fishing_stats_filtered_empty_title),
                hint = stringResource(R.string.fishing_stats_filtered_empty_hint),
                modifier = Modifier.padding(vertical = MaaDesignTokens.Spacing.md),
                action = if (hasFilters) {
                    {
                        MaaOutlinedButton(onClick = onResetFilters) {
                            Text(stringResource(R.string.fishing_stats_reset_filters))
                        }
                    }
                } else {
                    null
                },
            )
        } else {
            Text(
                text = stringResource(R.string.fishing_stats_sessions_tap_hint),
                style = MaterialTheme.typography.labelSmall,
                color = MaterialTheme.colorScheme.onSurfaceVariant,
            )
            Column(verticalArrangement = Arrangement.spacedBy(MaaDesignTokens.Spacing.sm)) {
                visible.forEach { session ->
                    val profitEstimate = remember(session, profitEstimator, profitOptions) {
                        profitEstimator.estimateSession(session, profitOptions)
                    }
                    SessionRecordTile(
                        session = session,
                        singleDayScope = dayHeaderKey != null,
                        selected = selectedSessionId != null && session.sessionId == selectedSessionId,
                        profitText = if (profitEstimate.hasPricedData) {
                            FishProfitEstimator.formatCoins(profitEstimate.estimatedCoins)
                        } else {
                            null
                        },
                        onInspectSession = { onSelectSession(session) },
                        onInspectSpecies = onInspectSpecies,
                    )
                }
            }
            if (sessions.size > INITIAL_SESSIONS_LIMIT) {
                MaaOutlinedButton(
                    onClick = onToggleExpand,
                    modifier = Modifier.fillMaxWidth(),
                ) {
                    Text(
                        text = if (expanded) {
                            stringResource(R.string.fishing_stats_sessions_collapse)
                        } else {
                            stringResource(
                                R.string.fishing_stats_sessions_expand,
                                sessions.size - INITIAL_SESSIONS_LIMIT,
                            )
                        },
                    )
                }
            }
        }
    }
}

@OptIn(ExperimentalLayoutApi::class)
@Composable
internal fun SessionRecordTile(
    session: FishingSessionRecord,
    singleDayScope: Boolean,
    selected: Boolean,
    profitText: String?,
    onInspectSession: () -> Unit,
    onInspectSpecies: (String) -> Unit,
) {
    val scheme = MaterialTheme.colorScheme
    val palette = MaaTheme.palette
    val style = MaaTheme.style
    val shape = RoundedCornerShape(style.radii.inner)
    val (statusRes, statusTone) = when (session.status) {
        FishingSessionRecord.STATUS_RUNNING -> R.string.fishing_stats_session_status_running to palette.success
        FishingSessionRecord.STATUS_STOPPED -> R.string.fishing_stats_session_status_stopped to palette.warning
        FishingSessionRecord.STATUS_INTERRUPTED -> {
            val reasonRes = com.aliothmoon.maafw.stats.EatDiagnostics.resolveLabelRes(session.interruptReason)
                ?: when (session.interruptReason?.lowercase()) {
                    FishingSessionRecord.REASON_NO_CATCH_TIMEOUT -> R.string.fishing_stats_interrupt_no_catch_timeout
                    FishingSessionRecord.REASON_COAST_SEARCH_FAILED -> R.string.fishing_stats_interrupt_coast_search_failed
                    FishingSessionRecord.REASON_VISIT_RECOVERY_FAILED -> R.string.fishing_stats_interrupt_visit_recovery_failed
                    FishingSessionRecord.REASON_NETWORK_FATAL -> R.string.fishing_stats_interrupt_network_fatal
                    FishingSessionRecord.REASON_BAG_FULL -> R.string.fishing_stats_interrupt_bag_full
                    FishingSessionRecord.REASON_STAMINA_EMPTY -> R.string.fishing_stats_interrupt_stamina_empty
                    FishingSessionRecord.REASON_HUD_LOST -> R.string.fishing_stats_interrupt_hud_lost
                    else -> R.string.fishing_stats_session_status_interrupted
                }
            val tone = if (com.aliothmoon.maafw.stats.EatDiagnostics.isEatReason(session.interruptReason)) {
                palette.warning
            } else {
                palette.neutral
            }
            reasonRes to tone
        }
        else -> {
            val completedRes = if (session.rolloverSplit) {
                R.string.fishing_stats_session_status_rollover_split
            } else {
                R.string.fishing_stats_session_status_completed
            }
            completedRes to palette.info
        }
    }
    val fishList = remember(session.fishCounts, session.fishRarityHints) {
        session.fishCounts.entries
            .map { (name, count) ->
                Triple(name, count, FishRarityCatalog.resolveRarity(name, session.fishRarityHints[name]))
            }
            .sortedWith(compareBy<Triple<String, Int, FishRarity>> { it.third.sortRank }.thenByDescending { it.second })
    }

    Surface(
        modifier = Modifier
            .fillMaxWidth()
            .maaClickable(shape = shape, onClick = onInspectSession),
        shape = shape,
        color = if (selected) scheme.primaryContainer.copy(alpha = 0.28f) else innerTileContainerColor(),
        border = if (selected) {
            BorderStroke(1.5.dp, scheme.primary.copy(alpha = 0.72f))
        } else {
            innerTileBorder()
        },
    ) {
        Column(
            modifier = Modifier.padding(MaaDesignTokens.Spacing.md),
            verticalArrangement = Arrangement.spacedBy(MaaDesignTokens.Spacing.xs),
        ) {
            Row(
                modifier = Modifier.fillMaxWidth(),
                horizontalArrangement = Arrangement.SpaceBetween,
                verticalAlignment = Alignment.CenterVertically,
            ) {
                Row(
                    verticalAlignment = Alignment.CenterVertically,
                    horizontalArrangement = Arrangement.spacedBy(MaaDesignTokens.Spacing.xs),
                    modifier = Modifier.weight(1f),
                ) {
                    Box(
                        modifier = Modifier
                            .clip(RoundedCornerShape(4.dp))
                            .background(scheme.primaryContainer)
                            .padding(horizontal = 6.dp, vertical = 2.dp),
                    ) {
                        Text(
                            text = stringResource(modeLabelRes(session.fishingMode)),
                            style = MaterialTheme.typography.labelSmall,
                            fontWeight = FontWeight.SemiBold,
                            color = scheme.onPrimaryContainer,
                            maxLines = 1,
                        )
                    }
                    Text(
                        text = formatSessionTime(
                            startedAtMs = session.startedAtMs,
                            endedAtMs = session.endedAtMs,
                            rolloverSplit = session.rolloverSplit,
                            singleDay = singleDayScope,
                        ),
                        style = MaterialTheme.typography.labelMedium.copy(fontFeatureSettings = "tnum"),
                        color = scheme.onSurfaceVariant,
                        maxLines = 1,
                    )
                    Box(
                        modifier = Modifier
                            .clip(RoundedCornerShape(4.dp))
                            .background(statusTone.container)
                            .padding(horizontal = 5.dp, vertical = 1.dp),
                    ) {
                        Text(
                            text = stringResource(statusRes),
                            style = MaterialTheme.typography.labelSmall.copy(fontSize = 10.sp),
                            color = statusTone.content,
                            maxLines = 1,
                        )
                    }
                }
                Text(
                    text = formatDuration(session.durationSecs),
                    style = MaterialTheme.typography.labelMedium.copy(fontFeatureSettings = "tnum"),
                    fontWeight = FontWeight.SemiBold,
                    color = scheme.onSurface,
                )
            }

            Row(
                modifier = Modifier.fillMaxWidth(),
                horizontalArrangement = Arrangement.SpaceBetween,
                verticalAlignment = Alignment.CenterVertically,
            ) {
                Row(
                    verticalAlignment = Alignment.CenterVertically,
                    horizontalArrangement = Arrangement.spacedBy(MaaDesignTokens.Spacing.xs),
                ) {
                    Text(
                        text = "${session.catches} ${stringResource(R.string.fishing_stats_unit_fish)}",
                        style = MaterialTheme.typography.titleMedium.copy(fontFeatureSettings = "tnum"),
                        fontWeight = FontWeight.Bold,
                        color = scheme.onSurface,
                    )
                    if (profitText != null) {
                        Box(
                            modifier = Modifier
                                .clip(RoundedCornerShape(4.dp))
                                .background(palette.warning.container.copy(alpha = 0.75f))
                                .padding(horizontal = 6.dp, vertical = 2.dp),
                        ) {
                            Text(
                                text = stringResource(R.string.fishing_stats_session_profit_inline, profitText),
                                style = MaterialTheme.typography.labelSmall.copy(fontFeatureSettings = "tnum"),
                                fontWeight = FontWeight.SemiBold,
                                color = palette.warning.content,
                                maxLines = 1,
                            )
                        }
                    }
                }
                Row(horizontalArrangement = Arrangement.spacedBy(MaaDesignTokens.Spacing.xs)) {
                    MiniCountPill(
                        label = stringResource(R.string.fishing_stats_rarity_gold_short),
                        count = session.goldRarityCatches,
                        tone = palette.warning,
                    )
                    MiniCountPill(
                        label = stringResource(R.string.fishing_stats_rarity_purple_short),
                        count = session.purpleRarityCatches,
                        tone = palette.violet,
                    )
                    MiniCountPill(
                        label = stringResource(R.string.fishing_stats_rarity_normal_short),
                        count = session.normalRarityCatches,
                        tone = palette.info,
                    )
                }
            }

            val strategyBadges = remember(
                session.mode,
                session.targetQuality,
                session.patrolStrategy,
                session.castStrategy,
                session.lineModel,
            ) {
                com.aliothmoon.maafw.stats.FishingStrategyFormatter.buildBadges(session)
            }
            if (strategyBadges.isNotEmpty()) {
                val ctx = LocalContext.current
                FlowRow(
                    horizontalArrangement = Arrangement.spacedBy(MaaDesignTokens.Spacing.xs),
                    verticalArrangement = Arrangement.spacedBy(MaaDesignTokens.Spacing.xxs),
                ) {
                    strategyBadges.forEach { badge ->
                        val bgColor = when {
                            badge.isFallback -> palette.warning.container.copy(alpha = 0.72f)
                            badge.isUnrecorded -> scheme.surfaceVariant.copy(alpha = 0.65f)
                            else -> scheme.secondaryContainer.copy(alpha = 0.65f)
                        }
                        val fgColor = when {
                            badge.isFallback -> palette.warning.content
                            badge.isUnrecorded -> scheme.onSurfaceVariant
                            else -> scheme.onSecondaryContainer
                        }
                        Box(
                            modifier = Modifier
                                .clip(RoundedCornerShape(4.dp))
                                .background(bgColor)
                                .padding(horizontal = 6.dp, vertical = 2.dp),
                        ) {
                            Text(
                                text = "${stringResource(badge.labelRes)}: ${badge.resolveValue(ctx)}",
                                style = MaterialTheme.typography.labelSmall.copy(fontSize = 10.sp),
                                color = fgColor,
                                maxLines = 1,
                            )
                        }
                    }
                }
            }

            Row(
                modifier = Modifier.fillMaxWidth(),
                horizontalArrangement = Arrangement.SpaceBetween,
                verticalAlignment = Alignment.CenterVertically,
            ) {
                Text(
                    text = stringResource(
                        R.string.fishing_stats_session_rate_line,
                        formatRate2(session.catchesPerMinute),
                        formatRate1(session.estimatedCatchesPerHour),
                        session.casts,
                        formatRate1(session.catchRatePct),
                    ),
                    style = MaterialTheme.typography.bodySmall.copy(fontFeatureSettings = "tnum"),
                    color = scheme.onSurfaceVariant,
                    modifier = Modifier.weight(1f),
                )
                Row(
                    verticalAlignment = Alignment.CenterVertically,
                    horizontalArrangement = Arrangement.spacedBy(2.dp),
                ) {
                    Text(
                        text = stringResource(
                            if (selected) {
                                R.string.fishing_stats_session_selected_badge
                            } else {
                                R.string.fishing_stats_session_inspect
                            },
                        ),
                        style = MaterialTheme.typography.labelSmall,
                        fontWeight = FontWeight.SemiBold,
                        color = scheme.primary,
                    )
                    if (!selected) {
                        Icon(
                            imageVector = MaaIcons.KeyboardArrowRight,
                            contentDescription = null,
                            tint = scheme.primary,
                            modifier = Modifier.size(14.dp),
                        )
                    }
                }
            }

            EatDiagnosticsAdviceBanner(session.interruptReason)

            if (fishList.isNotEmpty()) {
                val maxTags = 8
                FlowRow(
                    horizontalArrangement = Arrangement.spacedBy(MaaDesignTokens.Spacing.xs),
                    verticalArrangement = Arrangement.spacedBy(MaaDesignTokens.Spacing.xs),
                ) {
                    fishList.take(maxTags).forEach { (name, count, rarity) ->
                        val tone = rarityTone(rarity)
                        val tagShape = RoundedCornerShape(6.dp)
                        Row(
                            modifier = Modifier
                                .clip(tagShape)
                                .background(tone.container.copy(alpha = 0.65f))
                                .maaClickable(shape = tagShape, onClick = { onInspectSpecies(name) })
                                .padding(horizontal = 6.dp, vertical = 2.dp),
                            verticalAlignment = Alignment.CenterVertically,
                            horizontalArrangement = Arrangement.spacedBy(4.dp),
                        ) {
                            HandbookItemIcon(
                                itemName = name,
                                size = 18.dp,
                                contentDescription = name,
                                fallback = {
                                    Box(
                                        modifier = Modifier
                                            .size(MaaDesignTokens.IconSize.dotSm)
                                            .clip(CircleShape)
                                            .background(tone.content),
                                    )
                                },
                            )
                            Text(
                                text = "$name ×$count",
                                style = MaterialTheme.typography.labelSmall.copy(fontFeatureSettings = "tnum"),
                                color = scheme.onSurface,
                                maxLines = 1,
                            )
                        }
                    }
                    if (fishList.size > maxTags) {
                        Box(
                            modifier = Modifier
                                .clip(RoundedCornerShape(6.dp))
                                .background(scheme.surfaceVariant)
                                .padding(horizontal = 6.dp, vertical = 2.dp),
                        ) {
                            Text(
                                text = "+${fishList.size - maxTags}",
                                style = MaterialTheme.typography.labelSmall.copy(fontFeatureSettings = "tnum"),
                                color = scheme.onSurfaceVariant,
                            )
                        }
                    }
                }
            }
        }
    }
}
