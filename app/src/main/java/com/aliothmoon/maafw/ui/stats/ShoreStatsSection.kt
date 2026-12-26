package com.aliothmoon.maafw.ui.stats

import androidx.annotation.StringRes
import androidx.compose.foundation.BorderStroke
import androidx.compose.foundation.background
import androidx.compose.foundation.border
import androidx.compose.foundation.horizontalScroll
import androidx.compose.foundation.layout.Arrangement
import androidx.compose.foundation.layout.Box
import androidx.compose.foundation.layout.Column
import androidx.compose.foundation.layout.ExperimentalLayoutApi
import androidx.compose.foundation.layout.FlowRow
import androidx.compose.foundation.layout.IntrinsicSize
import androidx.compose.foundation.layout.PaddingValues
import androidx.compose.foundation.layout.Row
import androidx.compose.foundation.layout.fillMaxHeight
import androidx.compose.foundation.layout.fillMaxWidth
import androidx.compose.foundation.layout.height
import androidx.compose.foundation.layout.padding
import androidx.compose.foundation.layout.size
import androidx.compose.foundation.lazy.LazyListScope
import androidx.compose.foundation.rememberScrollState
import androidx.compose.foundation.shape.CircleShape
import androidx.compose.foundation.shape.RoundedCornerShape
import androidx.compose.material.icons.Icons
import androidx.compose.material.icons.automirrored.filled.KeyboardArrowLeft
import androidx.compose.material.icons.automirrored.filled.KeyboardArrowRight
import androidx.compose.material.icons.outlined.AutoAwesome
import androidx.compose.material.icons.outlined.DeleteOutline
import androidx.compose.material3.AlertDialog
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
import androidx.compose.ui.res.stringResource
import androidx.compose.ui.text.font.FontWeight
import androidx.compose.ui.text.style.TextAlign
import androidx.compose.ui.text.style.TextOverflow
import androidx.compose.ui.unit.dp
import androidx.compose.ui.unit.sp
import com.aliothmoon.maafw.R
import com.aliothmoon.maafw.stats.FishProfitEstimator
import com.aliothmoon.maafw.stats.FishRarity
import com.aliothmoon.maafw.stats.FishingSessionRecord
import com.aliothmoon.maafw.stats.HarvestCatalog
import com.aliothmoon.maafw.stats.HarvestKind
import com.aliothmoon.maafw.stats.HarvestKindSummary
import com.aliothmoon.maafw.stats.HarvestLedgerSnapshot
import com.aliothmoon.maafw.stats.HarvestSessionRecord
import com.aliothmoon.maafw.stats.calcSharePct
import com.aliothmoon.maafw.theme.MaaDesignTokens
import com.aliothmoon.maafw.theme.MaaIcons
import com.aliothmoon.maafw.theme.MaaTheme
import com.aliothmoon.maafw.ui.components.MaaCard
import com.aliothmoon.maafw.ui.components.MaaChoiceChip
import com.aliothmoon.maafw.ui.components.MaaEmptyState
import com.aliothmoon.maafw.ui.components.MaaIconButton
import com.aliothmoon.maafw.ui.components.MaaOutlinedButton
import com.aliothmoon.maafw.ui.components.maaClickable
import com.aliothmoon.maafw.ui.handbook.HandbookItemIcon
import com.aliothmoon.maafw.ui.stats.charts.HarvestHourlyRadiantChartCard
import com.aliothmoon.maafw.ui.stats.charts.RadiantNormalSplitBar

internal enum class ShoreSpeciesFilterTab(@param:StringRes val labelRes: Int) {
    ALL(R.string.fishing_stats_species_tab_all),
    GOLD(R.string.fishing_stats_species_tab_gold),
    PURPLE(R.string.fishing_stats_species_tab_purple),
    NORMAL(R.string.fishing_stats_species_tab_normal),
    RADIANT(R.string.fishing_stats_species_tab_radiant),
    COLLECTIBLES(R.string.shore_stats_tab_collectibles),
}

@StringRes
internal fun shoreNavModeLabelRes(navMode: String?): Int = when (navMode?.trim()?.lowercase()) {
    "hybrid_pd_map" -> R.string.shore_stats_nav_hybrid
    "coastal_visual" -> R.string.shore_stats_nav_visual
    "map_patrol" -> R.string.shore_stats_nav_map
    "white_line" -> R.string.shore_stats_nav_whiteline
    else -> R.string.shore_stats_nav_default
}

/**
 * 海钓风格赶海统计面板：
 * - 复用海钓页 2×2 核心 KPI 网格、按次切换导航条、收获构成比例条、生物贴图榜单与场次流水卡片；
 * - 展示赶海预估总收获/小时、海洋生物/小时、贝壳/小时、珊瑚枝/小时与 82 种海岸生物及材料真实贴图；
 * - 完全隔离于 [com.aliothmoon.maafw.stats.FishingStatsStore]，绝不与钓鱼场次串线。
 */
internal fun LazyListScope.shoreStatsSection(
    scope: HarvestViewScope,
    todayKey: String,
    snapshot: HarvestLedgerSnapshot,
    selectedSessionId: String?,
    selectedNavMode: String?,
    speciesTab: ShoreSpeciesFilterTab,
    speciesExpanded: Boolean,
    sessionsExpanded: Boolean,
    onSelectScope: (HarvestViewScope) -> Unit,
    onSelectNavMode: (String?) -> Unit,
    onSelectSession: (HarvestSessionRecord) -> Unit,
    onShiftSession: (Int) -> Unit,
    onRequestDeleteSession: (HarvestSessionRecord) -> Unit,
    onSelectSpeciesTab: (ShoreSpeciesFilterTab) -> Unit,
    onToggleSpeciesExpanded: () -> Unit,
    onToggleSessionsExpanded: () -> Unit,
    onInspectSpecies: (String) -> Unit,
) {
    val allShoreSessions = snapshot.sessions.filter { it.harvestKind == HarvestKind.SHORE }
    val availableNavModes = allShoreSessions
        .mapNotNull { it.navMode?.trim()?.takeIf(String::isNotEmpty) }
        .distinct()
    val filteredSessions = allShoreSessions.filter { rec ->
        val modeMatch = selectedNavMode == null || rec.navMode.equals(selectedNavMode, ignoreCase = true)
        val dayMatch = scope != HarvestViewScope.TODAY || rec.dayKey == todayKey
        modeMatch && dayMatch
    }
    val sessionCandidates = if (selectedNavMode == null) {
        allShoreSessions
    } else {
        allShoreSessions.filter { it.navMode.equals(selectedNavMode, ignoreCase = true) }
    }
    val selectedSessionIndex = if (selectedSessionId != null) {
        sessionCandidates.indexOfFirst { it.sessionId == selectedSessionId }.takeIf { it >= 0 } ?: 0
    } else {
        0
    }
    val selectedSession = sessionCandidates.getOrNull(selectedSessionIndex)

    val activeSnapshot = HarvestLedgerSnapshot(
        updatedAtMs = snapshot.updatedAtMs,
        sessions = when (scope) {
            HarvestViewScope.SESSION -> listOfNotNull(selectedSession)
            HarvestViewScope.TODAY -> filteredSessions
            HarvestViewScope.ALL -> if (selectedNavMode == null) {
                allShoreSessions
            } else {
                allShoreSessions.filter { it.navMode.equals(selectedNavMode, ignoreCase = true) }
            }
        },
        unrecognized = snapshot.unrecognized,
    )

    // 过滤历史旧账本中残留的贝壳/珊瑚 OCR 文本，仅展示真正待补词的未知原文
    val unrecognizedForShore = snapshot.unrecognized.filter { entry ->
        (entry.kindHint.isBlank() || entry.kindHint.equals(HarvestKind.SHORE.wire, ignoreCase = true)) &&
            HarvestCatalog.classifyShoreCollectible(entry.rawText) == null
    }

    // 1. 范围切换 + 寻路模式筛选 + 分次切换导航条（对齐海钓 ScopeControlsSection）
    item(key = "shore_scope_controls") {
        val catalog = rememberHarvestCatalog()
        val selectedSessionCoins = remember(selectedSession, catalog) {
            selectedSession?.let { s ->
                val sum = HarvestLedgerSnapshot(sessions = listOf(s)).summarize(HarvestKind.SHORE, catalog = catalog)
                if (sum.estimatedCoins > 0L) FishProfitEstimator.formatCoins(sum.estimatedCoins) else null
            }
        }
        ShoreScopeControlsSection(
            scope = scope,
            selectedNavMode = selectedNavMode,
            availableNavModes = availableNavModes,
            selectedSession = selectedSession,
            selectedSessionIndex = if (selectedSession != null) selectedSessionIndex else -1,
            totalSessionCandidates = sessionCandidates.size,
            selectedSessionCoinsText = selectedSessionCoins,
            onSelectScope = onSelectScope,
            onSelectNavMode = onSelectNavMode,
            onShiftSession = onShiftSession,
            onRequestDeleteSession = onRequestDeleteSession,
        )
    }

    // 2. 海钓同款 2×2 核心 KPI 网格（总收获 / 实时速率与每小时预估 / 贝壳珊瑚钳子贴图预估 / 累计时长与高频生物）
    item(key = "shore_kpi_grid") {
        val catalog = rememberHarvestCatalog()
        val summary = remember(activeSnapshot, catalog) {
            activeSnapshot.summarize(kind = HarvestKind.SHORE, catalog = catalog)
        }
        ShoreKpiMetricsGrid(
            summary = summary,
            catalog = catalog,
            onInspectTopSpecies = onInspectSpecies,
        )
    }

    if (allShoreSessions.isEmpty() && unrecognizedForShore.isEmpty()) {
        item(key = "shore_empty_state") {
            MaaCard {
                MaaEmptyState(
                    icon = MaaIcons.Telemetry,
                    title = stringResource(R.string.harvest_empty_title),
                    hint = stringResource(R.string.harvest_empty_shore_hint),
                    modifier = Modifier.padding(vertical = MaaDesignTokens.Spacing.lg),
                )
            }
        }
        return
    }

    // 3. 收获构成与品质分布（金/紫/普 + 贝壳/珊瑚占比 + 焕彩拆分条）
    item(key = "shore_composition_card") {
        val catalog = rememberHarvestCatalog()
        val summary = remember(activeSnapshot, catalog) {
            activeSnapshot.summarize(kind = HarvestKind.SHORE, catalog = catalog)
        }
        if (summary.totalYieldCount > 0) {
            ShoreCompositionAndRarityCard(summary = summary)
        }
    }

    // 4. 24 小时赶海焕彩/普通时段柱状图
    item(key = "shore_hourly_chart") {
        val catalog = rememberHarvestCatalog()
        val summary = remember(activeSnapshot, catalog) {
            activeSnapshot.summarize(kind = HarvestKind.SHORE, catalog = catalog)
        }
        if (summary.totalCount > 0) {
            HarvestHourlyRadiantChartCard(summary = summary)
        }
    }

    // 5. 海洋生物与贝壳/珊瑚枝贴图榜单（对齐海钓 SpeciesLeaderboardCard）
    item(key = "shore_species_leaderboard") {
        val catalog = rememberHarvestCatalog()
        val summary = remember(activeSnapshot, catalog) {
            activeSnapshot.summarize(kind = HarvestKind.SHORE, catalog = catalog)
        }
        if (summary.totalYieldCount > 0) {
            ShoreSpeciesAndCollectiblesCard(
                summary = summary,
                catalog = catalog,
                activeTab = speciesTab,
                expanded = speciesExpanded,
                onSelectTab = onSelectSpeciesTab,
                onToggleExpand = onToggleSpeciesExpanded,
                onInspectSpecies = onInspectSpecies,
            )
        }
    }

    // 6. 按次切换场次流水卡片（对齐海钓 SessionsFeedCard）
    item(key = "shore_sessions_feed") {
        val listSessions = if (scope == HarvestViewScope.SESSION) sessionCandidates else filteredSessions
        ShoreSessionsFeedCard(
            sessions = listSessions,
            isSessionScope = scope == HarvestViewScope.SESSION,
            selectedSessionId = if (scope == HarvestViewScope.SESSION) selectedSession?.sessionId else null,
            expanded = sessionsExpanded,
            onToggleExpand = onToggleSessionsExpanded,
            onSelectSession = onSelectSession,
            onInspectSpecies = onInspectSpecies,
        )
    }

    // 7. 真正未识别 OCR 原文（已剥离贝壳与珊瑚枝，无数据时自动隐藏）
    if (unrecognizedForShore.isNotEmpty()) {
        item(key = "shore_unrecognized_list") {
            MaaCard(title = stringResource(R.string.harvest_unrecognized_title)) {
                Column(verticalArrangement = Arrangement.spacedBy(MaaDesignTokens.Spacing.xs)) {
                    unrecognizedForShore.forEach { entry ->
                        Text(
                            text = "• ${entry.rawText} (×${entry.count})",
                            style = MaterialTheme.typography.bodySmall,
                            color = MaterialTheme.colorScheme.onSurfaceVariant,
                        )
                    }
                }
            }
        }
    }
}

@Composable
private fun ShoreScopeControlsSection(
    scope: HarvestViewScope,
    selectedNavMode: String?,
    availableNavModes: List<String>,
    selectedSession: HarvestSessionRecord?,
    selectedSessionIndex: Int,
    totalSessionCandidates: Int,
    selectedSessionCoinsText: String?,
    onSelectScope: (HarvestViewScope) -> Unit,
    onSelectNavMode: (String?) -> Unit,
    onShiftSession: (Int) -> Unit,
    onRequestDeleteSession: (HarvestSessionRecord) -> Unit,
) {
    val scheme = MaterialTheme.colorScheme
    val style = MaaTheme.style
    Column(verticalArrangement = Arrangement.spacedBy(MaaDesignTokens.Spacing.sm)) {
        Row(
            modifier = Modifier
                .fillMaxWidth()
                .horizontalScroll(rememberScrollState()),
            horizontalArrangement = Arrangement.spacedBy(MaaDesignTokens.Spacing.xs),
            verticalAlignment = Alignment.CenterVertically,
        ) {
            MaaChoiceChip(
                selected = scope == HarvestViewScope.ALL,
                onClick = { onSelectScope(HarvestViewScope.ALL) },
                label = stringResource(R.string.shore_stats_scope_all),
            )
            MaaChoiceChip(
                selected = scope == HarvestViewScope.TODAY,
                onClick = { onSelectScope(HarvestViewScope.TODAY) },
                label = stringResource(R.string.shore_stats_scope_today),
            )
            MaaChoiceChip(
                selected = scope == HarvestViewScope.SESSION,
                onClick = { onSelectScope(HarvestViewScope.SESSION) },
                label = stringResource(R.string.shore_stats_scope_session),
            )
        }

        if (availableNavModes.size >= 2) {
            Row(
                modifier = Modifier
                    .fillMaxWidth()
                    .horizontalScroll(rememberScrollState()),
                horizontalArrangement = Arrangement.spacedBy(MaaDesignTokens.Spacing.xs),
                verticalAlignment = Alignment.CenterVertically,
            ) {
                MaaChoiceChip(
                    selected = selectedNavMode == null,
                    onClick = { onSelectNavMode(null) },
                    label = stringResource(R.string.shore_stats_nav_all),
                )
                availableNavModes.forEach { mode ->
                    MaaChoiceChip(
                        selected = selectedNavMode.equals(mode, ignoreCase = true),
                        onClick = {
                            onSelectNavMode(if (selectedNavMode.equals(mode, ignoreCase = true)) null else mode)
                        },
                        label = stringResource(shoreNavModeLabelRes(mode)),
                    )
                }
            }
        }

        if (scope == HarvestViewScope.SESSION) {
            val canGoOlder = selectedSessionIndex >= 0 && selectedSessionIndex < totalSessionCandidates - 1
            val canGoNewer = selectedSessionIndex > 0
            Surface(
                modifier = Modifier.fillMaxWidth(),
                shape = RoundedCornerShape(style.radii.inner),
                color = innerTileContainerColor(),
                border = innerTileBorder(),
            ) {
                Row(
                    modifier = Modifier
                        .fillMaxWidth()
                        .padding(horizontal = MaaDesignTokens.Spacing.xs, vertical = MaaDesignTokens.Spacing.xs),
                    verticalAlignment = Alignment.CenterVertically,
                    horizontalArrangement = Arrangement.SpaceBetween,
                ) {
                    MaaIconButton(
                        enabled = canGoOlder,
                        onClick = { onShiftSession(-1) },
                    ) {
                        Icon(
                            imageVector = Icons.AutoMirrored.Filled.KeyboardArrowLeft,
                            contentDescription = stringResource(R.string.fishing_stats_prev_session),
                            modifier = Modifier.size(MaaDesignTokens.IconSize.md),
                        )
                    }
                    if (selectedSession == null) {
                        Text(
                            text = stringResource(R.string.fishing_stats_session_nav_empty),
                            style = MaterialTheme.typography.bodySmall,
                            color = scheme.onSurfaceVariant,
                            textAlign = TextAlign.Center,
                            modifier = Modifier.weight(1f),
                        )
                    } else {
                        val timeText = formatSessionTime(
                            startedAtMs = selectedSession.startedAtMs,
                            endedAtMs = selectedSession.endedAtMs,
                            rolloverSplit = selectedSession.rolloverSplit,
                            singleDay = false,
                        )
                        val durationText = formatDuration(selectedSession.effectiveDurationSecs)
                        Column(
                            modifier = Modifier
                                .weight(1f)
                                .padding(horizontal = MaaDesignTokens.Spacing.xs),
                            horizontalAlignment = Alignment.CenterHorizontally,
                            verticalArrangement = Arrangement.spacedBy(2.dp),
                        ) {
                            Row(
                                verticalAlignment = Alignment.CenterVertically,
                                horizontalArrangement = Arrangement.spacedBy(MaaDesignTokens.Spacing.xs),
                            ) {
                                Text(
                                    text = stringResource(
                                        R.string.fishing_stats_session_nav_index,
                                        selectedSessionIndex + 1,
                                        totalSessionCandidates,
                                    ),
                                    style = MaterialTheme.typography.labelSmall.copy(fontFeatureSettings = "tnum"),
                                    fontWeight = FontWeight.SemiBold,
                                    color = scheme.primary,
                                )
                                Text(
                                    text = stringResource(shoreNavModeLabelRes(selectedSession.navMode)),
                                    style = MaterialTheme.typography.titleSmall,
                                    fontWeight = FontWeight.SemiBold,
                                    color = scheme.onSurface,
                                    maxLines = 1,
                                    overflow = TextOverflow.Ellipsis,
                                )
                            }
                            Text(
                                text = buildString {
                                    append(
                                        stringResource(
                                            R.string.shore_stats_session_nav_summary,
                                            timeText,
                                            selectedSession.totalYieldCount,
                                            durationText,
                                        ),
                                    )
                                    if (selectedSessionCoinsText != null) {
                                        append(" · ")
                                        append(
                                            stringResource(
                                                R.string.shore_stats_est_coins_fmt,
                                                selectedSessionCoinsText,
                                            ),
                                        )
                                    }
                                },
                                style = MaterialTheme.typography.labelSmall.copy(fontFeatureSettings = "tnum"),
                                color = scheme.onSurfaceVariant,
                                maxLines = 1,
                                overflow = TextOverflow.Ellipsis,
                            )
                        }
                    }
                    Row(verticalAlignment = Alignment.CenterVertically) {
                        MaaIconButton(
                            enabled = canGoNewer,
                            onClick = { onShiftSession(1) },
                        ) {
                            Icon(
                                imageVector = Icons.AutoMirrored.Filled.KeyboardArrowRight,
                                contentDescription = stringResource(R.string.fishing_stats_next_session),
                                modifier = Modifier.size(MaaDesignTokens.IconSize.md),
                            )
                        }
                        if (selectedSession != null) {
                            MaaIconButton(onClick = { onRequestDeleteSession(selectedSession) }) {
                                Icon(
                                    imageVector = Icons.Outlined.DeleteOutline,
                                    contentDescription = stringResource(R.string.shore_stats_delete_session_title),
                                    tint = scheme.error,
                                    modifier = Modifier.size(MaaDesignTokens.IconSize.sm),
                                )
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
private fun ShoreKpiMetricsGrid(
    summary: HarvestKindSummary,
    catalog: HarvestCatalog,
    onInspectTopSpecies: (String) -> Unit,
) {
    val palette = MaaTheme.palette
    val scheme = MaterialTheme.colorScheme
    val style = MaaTheme.style
    val radiantTone = radiantTone()

    Column(verticalArrangement = Arrangement.spacedBy(MaaDesignTokens.Spacing.sm)) {
        // 第一行：预估总收获与拆解 + 实时效率与每小时预估（主色高亮）
        Row(
            modifier = Modifier
                .fillMaxWidth()
                .height(IntrinsicSize.Max),
            horizontalArrangement = Arrangement.spacedBy(MaaDesignTokens.Spacing.sm),
        ) {
            MaaCard(
                modifier = Modifier
                    .weight(1f)
                    .fillMaxHeight(),
                contentPadding = PaddingValues(MaaDesignTokens.Spacing.md),
            ) {
                Text(
                    text = stringResource(R.string.shore_stats_kpi_yield_title),
                    style = MaterialTheme.typography.labelMedium,
                    color = scheme.onSurfaceVariant,
                    maxLines = 1,
                    overflow = TextOverflow.Ellipsis,
                )
                Row(
                    verticalAlignment = Alignment.Bottom,
                    horizontalArrangement = Arrangement.spacedBy(MaaDesignTokens.Spacing.xs),
                ) {
                    Text(
                        text = summary.totalYieldCount.toString(),
                        style = MaterialTheme.typography.headlineMedium.copy(fontFeatureSettings = "tnum"),
                        fontWeight = FontWeight.Bold,
                        color = scheme.onSurface,
                    )
                    Text(
                        text = stringResource(R.string.shore_stats_unit_item),
                        style = MaterialTheme.typography.labelMedium,
                        color = scheme.onSurfaceVariant,
                        modifier = Modifier.padding(bottom = 4.dp),
                    )
                }
                FlowRow(
                    horizontalArrangement = Arrangement.spacedBy(MaaDesignTokens.Spacing.xs),
                    verticalArrangement = Arrangement.spacedBy(MaaDesignTokens.Spacing.xs),
                ) {
                    MiniCountPill(
                        label = stringResource(R.string.shore_stats_pill_creature),
                        count = summary.creatureCount,
                        tone = palette.info,
                    )
                    MiniCountPill(
                        label = stringResource(R.string.shore_stats_pill_shell),
                        count = summary.shellsPicked,
                        tone = palette.warning,
                    )
                    MiniCountPill(
                        label = stringResource(R.string.shore_stats_pill_coral),
                        count = summary.coralsPicked,
                        tone = palette.violet,
                    )
                    if (summary.radiantCount > 0) {
                        MiniCountPill(
                            label = stringResource(R.string.fishing_stats_radiant_label),
                            count = summary.radiantCount,
                            tone = radiantTone,
                        )
                    }
                    if (summary.newCount > 0) {
                        MiniCountPill(
                            label = stringResource(R.string.fishing_stats_new_label),
                            count = summary.newCount,
                            tone = palette.success,
                        )
                    }
                }
            }

            val efficiencyShape = RoundedCornerShape(style.radii.card)
            Surface(
                modifier = Modifier
                    .weight(1f)
                    .fillMaxHeight(),
                shape = efficiencyShape,
                color = scheme.primaryContainer.copy(alpha = if (isDarkSurface()) 0.42f else 0.52f),
                border = BorderStroke(
                    width = style.cardBorderWidth.coerceAtLeast(MaaDesignTokens.Border.selected),
                    color = scheme.primary.copy(alpha = 0.45f),
                ),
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
                        Text(
                            text = stringResource(R.string.shore_stats_kpi_rate_title),
                            style = MaterialTheme.typography.labelMedium,
                            fontWeight = FontWeight.SemiBold,
                            color = scheme.primary,
                            maxLines = 1,
                            overflow = TextOverflow.Ellipsis,
                            modifier = Modifier.weight(1f),
                        )
                        val (sampleLabelRes, sampleTone) = when {
                            summary.totalYieldCount == 0 || summary.durationSecs == 0L ->
                                R.string.fishing_stats_sample_empty to palette.neutral
                            summary.durationSecs < STABLE_SAMPLE_SECS ->
                                R.string.fishing_stats_sample_short to palette.warning
                            else ->
                                R.string.fishing_stats_sample_stable to palette.success
                        }
                        Box(
                            modifier = Modifier
                                .clip(RoundedCornerShape(style.radii.inner))
                                .background(sampleTone.container)
                                .padding(horizontal = 6.dp, vertical = 2.dp),
                        ) {
                            Text(
                                text = stringResource(sampleLabelRes),
                                style = MaterialTheme.typography.labelSmall,
                                fontSize = 10.sp,
                                fontWeight = FontWeight.Medium,
                                color = sampleTone.content,
                                maxLines = 1,
                            )
                        }
                    }
                    Row(
                        verticalAlignment = Alignment.Bottom,
                        horizontalArrangement = Arrangement.spacedBy(MaaDesignTokens.Spacing.xs),
                    ) {
                        Text(
                            text = formatRate2(summary.yieldPerMinute),
                            style = MaterialTheme.typography.headlineMedium.copy(fontFeatureSettings = "tnum"),
                            fontWeight = FontWeight.Bold,
                            color = scheme.onSurface,
                        )
                        Text(
                            text = stringResource(R.string.shore_stats_rate_per_min_unit),
                            style = MaterialTheme.typography.labelSmall,
                            color = scheme.onSurfaceVariant,
                            modifier = Modifier.padding(bottom = 4.dp),
                        )
                    }
                    Text(
                        text = stringResource(
                            R.string.shore_stats_est_per_hour,
                            formatRate1(summary.estimatedYieldPerHour),
                        ),
                        style = MaterialTheme.typography.titleSmall.copy(fontFeatureSettings = "tnum"),
                        fontWeight = FontWeight.Bold,
                        color = scheme.primary,
                        maxLines = 1,
                        overflow = TextOverflow.Ellipsis,
                    )
                    Text(
                        text = stringResource(
                            R.string.shore_stats_est_creatures_per_hour,
                            formatRate1(summary.estimatedCreaturesPerHour),
                        ),
                        style = MaterialTheme.typography.bodySmall.copy(fontFeatureSettings = "tnum"),
                        color = scheme.onSurfaceVariant,
                        maxLines = 1,
                        overflow = TextOverflow.Ellipsis,
                    )
                }
            }
        }

        // 第二行：贝壳/珊瑚枝/赶海钳贴图预估 + 累计时长与高频生物（带生物贴图与预估金币）
        Row(
            modifier = Modifier
                .fillMaxWidth()
                .height(IntrinsicSize.Max),
            horizontalArrangement = Arrangement.spacedBy(MaaDesignTokens.Spacing.sm),
        ) {
            MaaCard(
                modifier = Modifier
                    .weight(1f)
                    .fillMaxHeight(),
                contentPadding = PaddingValues(MaaDesignTokens.Spacing.md),
            ) {
                Text(
                    text = stringResource(R.string.shore_stats_kpi_collectibles_title),
                    style = MaterialTheme.typography.labelMedium,
                    color = scheme.onSurfaceVariant,
                    maxLines = 1,
                    overflow = TextOverflow.Ellipsis,
                )
                ShoreMiniIconMetricRow(
                    iconKey = HarvestCatalog.ICON_KEY_SHELL,
                    label = stringResource(R.string.shore_stats_item_shell),
                    valueText = stringResource(
                        R.string.shore_stats_collectible_rate_fmt,
                        summary.shellsPicked,
                        formatRate1(summary.estimatedShellsPerHour),
                    ),
                )
                ShoreMiniIconMetricRow(
                    iconKey = HarvestCatalog.ICON_KEY_CORAL,
                    label = stringResource(R.string.shore_stats_item_coral),
                    valueText = stringResource(
                        R.string.shore_stats_collectible_rate_fmt,
                        summary.coralsPicked,
                        formatRate1(summary.estimatedCoralsPerHour),
                    ),
                )
                ShoreMiniIconMetricRow(
                    iconKey = HarvestCatalog.ICON_KEY_TONGS,
                    label = stringResource(R.string.shore_stats_item_tongs),
                    valueText = stringResource(
                        R.string.shore_stats_tongs_shoals_fmt,
                        summary.tongsCaught,
                        summary.shoalsSwept,
                    ),
                )
            }

            MaaCard(
                modifier = Modifier
                    .weight(1f)
                    .fillMaxHeight(),
                contentPadding = PaddingValues(MaaDesignTokens.Spacing.md),
            ) {
                Text(
                    text = stringResource(R.string.fishing_stats_kpi_duration_title),
                    style = MaterialTheme.typography.labelMedium,
                    color = scheme.onSurfaceVariant,
                    maxLines = 1,
                    overflow = TextOverflow.Ellipsis,
                )
                Text(
                    text = formatDuration(summary.durationSecs),
                    style = MaterialTheme.typography.headlineSmall.copy(fontFeatureSettings = "tnum"),
                    fontWeight = FontWeight.Bold,
                    color = scheme.onSurface,
                    maxLines = 1,
                    overflow = TextOverflow.Ellipsis,
                )
                Text(
                    text = stringResource(
                        R.string.fishing_stats_active_days_sessions,
                        summary.activeDays,
                        summary.sessionCount,
                    ),
                    style = MaterialTheme.typography.bodySmall.copy(fontFeatureSettings = "tnum"),
                    color = scheme.onSurfaceVariant,
                    maxLines = 1,
                )
                if (summary.estimatedCoins > 0L) {
                    Text(
                        text = stringResource(
                            R.string.shore_stats_est_coins_fmt,
                            FishProfitEstimator.formatCoins(summary.estimatedCoins),
                        ),
                        style = MaterialTheme.typography.labelSmall.copy(fontFeatureSettings = "tnum"),
                        fontWeight = FontWeight.SemiBold,
                        color = palette.warning.content,
                        maxLines = 1,
                        overflow = TextOverflow.Ellipsis,
                    )
                }
                val topSpecies = summary.speciesSplits.firstOrNull()
                if (topSpecies != null) {
                    val spec = remember(topSpecies.name, catalog) { catalog.findByNameOrAlias(topSpecies.name) }
                    val rarity = remember(spec) {
                        if (spec != null) FishRarity.fromWire(spec.rarity) else FishRarity.UNKNOWN
                    }
                    val tone = rarityTone(rarity)
                    Row(
                        modifier = Modifier
                            .clip(RoundedCornerShape(style.radii.inner))
                            .background(tone.container.copy(alpha = 0.7f))
                            .maaClickable(
                                shape = RoundedCornerShape(style.radii.inner),
                                onClick = { onInspectTopSpecies(topSpecies.name) },
                            )
                            .padding(horizontal = 6.dp, vertical = 3.dp),
                        verticalAlignment = Alignment.CenterVertically,
                        horizontalArrangement = Arrangement.spacedBy(MaaDesignTokens.Spacing.xs),
                    ) {
                        HandbookItemIcon(
                            itemName = topSpecies.name,
                            size = 22.dp,
                            contentDescription = topSpecies.name,
                            fallback = { RarityMiniPill(rarity = rarity, tone = tone) },
                        )
                        Text(
                            text = "${topSpecies.name} ×${topSpecies.totalCount}",
                            style = MaterialTheme.typography.labelSmall.copy(fontFeatureSettings = "tnum"),
                            fontWeight = FontWeight.SemiBold,
                            color = tone.content,
                            maxLines = 1,
                            overflow = TextOverflow.Ellipsis,
                        )
                    }
                }
            }
        }
    }
}

@Composable
private fun ShoreMiniIconMetricRow(
    iconKey: String,
    label: String,
    valueText: String,
) {
    val scheme = MaterialTheme.colorScheme
    Row(
        modifier = Modifier.fillMaxWidth(),
        verticalAlignment = Alignment.CenterVertically,
        horizontalArrangement = Arrangement.spacedBy(MaaDesignTokens.Spacing.xs),
    ) {
        HandbookItemIcon(
            itemName = iconKey,
            size = 20.dp,
            contentDescription = label,
            fallback = {
                Icon(
                    imageVector = MaaIcons.Telemetry,
                    contentDescription = label,
                    tint = scheme.primary,
                    modifier = Modifier.size(16.dp),
                )
            },
        )
        Text(
            text = label,
            style = MaterialTheme.typography.labelSmall,
            color = scheme.onSurfaceVariant,
            maxLines = 1,
        )
        Text(
            text = valueText,
            style = MaterialTheme.typography.labelSmall.copy(fontFeatureSettings = "tnum"),
            fontWeight = FontWeight.SemiBold,
            color = scheme.onSurface,
            maxLines = 1,
            overflow = TextOverflow.Ellipsis,
            textAlign = TextAlign.End,
            modifier = Modifier.weight(1f),
        )
    }
}

@Composable
private fun ShoreCompositionAndRarityCard(summary: HarvestKindSummary) {
    val palette = MaaTheme.palette
    val scheme = MaterialTheme.colorScheme
    val isArc = MaaTheme.style.isArcFlatLedger
    val total = summary.totalYieldCount
    val segments = listOf(
        Triple(R.string.fishing_stats_rarity_gold, summary.goldCount, palette.warning),
        Triple(R.string.fishing_stats_rarity_purple, summary.purpleCount, palette.violet),
        Triple(R.string.fishing_stats_rarity_normal, summary.normalCount, palette.info),
        Triple(R.string.shore_stats_item_shell, summary.shellsPicked, palette.success),
        Triple(R.string.shore_stats_item_coral, summary.coralsPicked, radiantTone()),
    )
    MaaCard(title = stringResource(R.string.shore_stats_composition_title)) {
        Row(
            modifier = Modifier
                .fillMaxWidth()
                .height(if (isArc) 6.dp else 12.dp)
                .clip(CircleShape)
                .background(scheme.surfaceVariant),
            horizontalArrangement = Arrangement.spacedBy(1.5.dp),
        ) {
            if (total > 0) {
                segments.forEach { (_, count, tone) ->
                    if (count > 0) {
                        Box(
                            modifier = Modifier
                                .weight(count.toFloat())
                                .fillMaxHeight()
                                .background(tone.content),
                        )
                    }
                }
            }
        }
        Column(verticalArrangement = Arrangement.spacedBy(MaaDesignTokens.Spacing.xs)) {
            segments.chunked(2).forEach { pair ->
                Row(
                    modifier = Modifier.fillMaxWidth(),
                    horizontalArrangement = Arrangement.spacedBy(MaaDesignTokens.Spacing.sm),
                ) {
                    pair.forEach { (labelRes, count, tone) ->
                        val pct = calcSharePct(count, total)
                        Row(
                            modifier = Modifier.weight(1f),
                            verticalAlignment = Alignment.CenterVertically,
                            horizontalArrangement = Arrangement.spacedBy(MaaDesignTokens.Spacing.xs),
                        ) {
                            Box(
                                modifier = Modifier
                                    .size(MaaDesignTokens.IconSize.dotMd)
                                    .clip(CircleShape)
                                    .background(tone.content),
                            )
                            Text(
                                text = stringResource(labelRes),
                                style = MaterialTheme.typography.bodySmall,
                                color = scheme.onSurfaceVariant,
                                maxLines = 1,
                                overflow = TextOverflow.Ellipsis,
                                modifier = Modifier.weight(1f),
                            )
                            Text(
                                text = "$count (${formatRate1(pct)}%)",
                                style = MaterialTheme.typography.labelMedium.copy(fontFeatureSettings = "tnum"),
                                fontWeight = FontWeight.SemiBold,
                                color = scheme.onSurface,
                                maxLines = 1,
                            )
                        }
                    }
                    if (pair.size == 1) {
                        Box(modifier = Modifier.weight(1f))
                    }
                }
            }
        }
        if (summary.totalCount > 0) {
            RadiantNormalSplitBar(
                totalCatches = summary.totalCount,
                radiantCatches = summary.radiantCount,
                normalFmtRes = R.string.shore_stats_split_normal_fmt,
                radiantFmtRes = R.string.shore_stats_split_radiant_fmt,
            )
        }
    }
}

@Composable
private fun ShoreSpeciesAndCollectiblesCard(
    summary: HarvestKindSummary,
    catalog: HarvestCatalog,
    activeTab: ShoreSpeciesFilterTab,
    expanded: Boolean,
    onSelectTab: (ShoreSpeciesFilterTab) -> Unit,
    onToggleExpand: () -> Unit,
    onInspectSpecies: (String) -> Unit,
) {
    val scheme = MaterialTheme.colorScheme
    val palette = MaaTheme.palette
    val style = MaaTheme.style
    val radiantTone = radiantTone()

    val enrichedSpecies = remember(summary, catalog) {
        summary.speciesSplits.map { item ->
            val spec = catalog.findByNameOrAlias(item.name)
            val rarity = if (spec != null) FishRarity.fromWire(spec.rarity) else FishRarity.UNKNOWN
            val unitPrice = spec?.price ?: 0
            Triple(item, rarity, unitPrice)
        }.sortedWith(
            compareBy<Triple<com.aliothmoon.maafw.stats.HarvestSpeciesSplitItem, FishRarity, Int>> { it.second.sortRank }
                .thenByDescending { it.first.totalCount }
                .thenByDescending { it.first.radiantCount }
                .thenBy { it.first.name },
        )
    }

    val collectibleCount = (if (summary.shellsPicked > 0) 1 else 0) + (if (summary.coralsPicked > 0) 1 else 0)
    val tabCounts = remember(enrichedSpecies, collectibleCount) {
        mapOf(
            ShoreSpeciesFilterTab.ALL to (enrichedSpecies.size + collectibleCount),
            ShoreSpeciesFilterTab.GOLD to enrichedSpecies.count { it.second == FishRarity.GOLD },
            ShoreSpeciesFilterTab.PURPLE to enrichedSpecies.count { it.second == FishRarity.PURPLE },
            ShoreSpeciesFilterTab.NORMAL to enrichedSpecies.count { it.second == FishRarity.NORMAL },
            ShoreSpeciesFilterTab.RADIANT to enrichedSpecies.count { it.first.radiantCount > 0 },
            ShoreSpeciesFilterTab.COLLECTIBLES to collectibleCount,
        )
    }
    val showCollectibles = activeTab == ShoreSpeciesFilterTab.ALL || activeTab == ShoreSpeciesFilterTab.COLLECTIBLES
    val filteredSpecies = remember(enrichedSpecies, activeTab) {
        when (activeTab) {
            ShoreSpeciesFilterTab.ALL -> enrichedSpecies
            ShoreSpeciesFilterTab.GOLD -> enrichedSpecies.filter { it.second == FishRarity.GOLD }
            ShoreSpeciesFilterTab.PURPLE -> enrichedSpecies.filter { it.second == FishRarity.PURPLE }
            ShoreSpeciesFilterTab.NORMAL -> enrichedSpecies.filter { it.second == FishRarity.NORMAL }
            ShoreSpeciesFilterTab.RADIANT -> enrichedSpecies.filter { it.first.radiantCount > 0 }
            ShoreSpeciesFilterTab.COLLECTIBLES -> emptyList()
        }
    }
    val visibleSpecies = remember(filteredSpecies, expanded) {
        if (expanded || filteredSpecies.size <= INITIAL_SPECIES_LIMIT) {
            filteredSpecies
        } else {
            filteredSpecies.take(INITIAL_SPECIES_LIMIT)
        }
    }

    MaaCard(title = stringResource(R.string.shore_stats_species_title)) {
        Text(
            text = stringResource(R.string.shore_stats_species_tap_hint),
            style = MaterialTheme.typography.bodySmall,
            color = scheme.onSurfaceVariant,
        )
        Row(
            modifier = Modifier
                .fillMaxWidth()
                .horizontalScroll(rememberScrollState()),
            horizontalArrangement = Arrangement.spacedBy(MaaDesignTokens.Spacing.xs),
        ) {
            ShoreSpeciesFilterTab.entries.forEach { tab ->
                val count = tabCounts[tab] ?: 0
                MaaChoiceChip(
                    label = "${stringResource(tab.labelRes)} ($count)",
                    selected = activeTab == tab,
                    onClick = { onSelectTab(tab) },
                )
            }
        }

        val hasCollectibleRows = showCollectibles && (summary.shellsPicked > 0 || summary.coralsPicked > 0)
        if (!hasCollectibleRows && filteredSpecies.isEmpty()) {
            Text(
                text = stringResource(R.string.fishing_stats_species_empty),
                style = MaterialTheme.typography.bodySmall,
                color = scheme.onSurfaceVariant,
                modifier = Modifier.padding(vertical = MaaDesignTokens.Spacing.sm),
            )
        } else {
            Column(verticalArrangement = Arrangement.spacedBy(MaaDesignTokens.Spacing.xs)) {
                if (showCollectibles && summary.shellsPicked > 0) {
                    ShoreCollectibleRowTile(
                        iconKey = HarvestCatalog.ICON_KEY_SHELL,
                        title = stringResource(R.string.shore_stats_item_shell),
                        count = summary.shellsPicked,
                        estPerHour = summary.estimatedShellsPerHour,
                        sharePct = calcSharePct(summary.shellsPicked, summary.totalYieldCount),
                        tone = palette.warning,
                    )
                }
                if (showCollectibles && summary.coralsPicked > 0) {
                    ShoreCollectibleRowTile(
                        iconKey = HarvestCatalog.ICON_KEY_CORAL,
                        title = stringResource(R.string.shore_stats_item_coral),
                        count = summary.coralsPicked,
                        estPerHour = summary.estimatedCoralsPerHour,
                        sharePct = calcSharePct(summary.coralsPicked, summary.totalYieldCount),
                        tone = palette.violet,
                    )
                }
                visibleSpecies.forEach { (item, rarity, unitPrice) ->
                    val tone = rarityTone(rarity)
                    val rowShape = RoundedCornerShape(style.radii.inner)
                    val iconShape = RoundedCornerShape(8.dp)
                    val sharePct = calcSharePct(item.totalCount, summary.totalYieldCount)
                    Surface(
                        modifier = Modifier
                            .fillMaxWidth()
                            .maaClickable(shape = rowShape, onClick = { onInspectSpecies(item.name) }),
                        shape = rowShape,
                        color = innerTileContainerColor(),
                        border = innerTileBorder(),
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
                                    fallback = { RarityMiniPill(rarity = rarity, tone = tone) },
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
                                    RarityMiniPill(rarity = rarity, tone = tone)
                                    Text(
                                        text = item.name,
                                        style = MaterialTheme.typography.bodyMedium,
                                        fontWeight = FontWeight.SemiBold,
                                        color = scheme.primary,
                                        maxLines = 1,
                                        overflow = TextOverflow.Ellipsis,
                                        modifier = Modifier.weight(1f, fill = false),
                                    )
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
                                    val barFraction = (sharePct / 100.0).toFloat().coerceIn(0.03f, 1f)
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
                                    text = "×${item.totalCount}",
                                    style = MaterialTheme.typography.titleSmall.copy(fontFeatureSettings = "tnum"),
                                    fontWeight = FontWeight.Bold,
                                    color = scheme.onSurface,
                                )
                                Text(
                                    text = if (unitPrice > 0) {
                                        "${formatRate1(sharePct)}% · ${FishProfitEstimator.formatCoins(unitPrice.toLong() * item.totalCount)}"
                                    } else {
                                        "${formatRate1(sharePct)}%"
                                    },
                                    style = MaterialTheme.typography.labelSmall.copy(fontFeatureSettings = "tnum"),
                                    color = scheme.onSurfaceVariant,
                                )
                            }
                        }
                    }
                }
            }
            if (filteredSpecies.size > INITIAL_SPECIES_LIMIT) {
                MaaOutlinedButton(
                    onClick = onToggleExpand,
                    modifier = Modifier.fillMaxWidth(),
                ) {
                    Text(
                        text = if (expanded) {
                            stringResource(R.string.fishing_stats_species_collapse)
                        } else {
                            stringResource(
                                R.string.fishing_stats_species_expand,
                                filteredSpecies.size - INITIAL_SPECIES_LIMIT,
                            )
                        },
                    )
                }
            }
        }
    }
}

@Composable
private fun ShoreCollectibleRowTile(
    iconKey: String,
    title: String,
    count: Int,
    estPerHour: Double,
    sharePct: Double,
    tone: com.aliothmoon.maafw.theme.MaaTone,
) {
    val scheme = MaterialTheme.colorScheme
    val style = MaaTheme.style
    val rowShape = RoundedCornerShape(style.radii.inner)
    val iconShape = RoundedCornerShape(8.dp)
    Surface(
        modifier = Modifier.fillMaxWidth(),
        shape = rowShape,
        color = innerTileContainerColor(),
        border = innerTileBorder(),
    ) {
        Row(
            modifier = Modifier
                .fillMaxWidth()
                .padding(horizontal = MaaDesignTokens.Spacing.md, vertical = MaaDesignTokens.Spacing.sm),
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
                    itemName = iconKey,
                    size = 36.dp,
                    contentDescription = title,
                    fallback = {
                        Icon(
                            imageVector = MaaIcons.Telemetry,
                            contentDescription = title,
                            tint = tone.content,
                            modifier = Modifier.size(20.dp),
                        )
                    },
                )
            }
            Column(
                modifier = Modifier.weight(1f),
                verticalArrangement = Arrangement.spacedBy(2.dp),
            ) {
                Text(
                    text = title,
                    style = MaterialTheme.typography.bodyMedium,
                    fontWeight = FontWeight.SemiBold,
                    color = scheme.onSurface,
                    maxLines = 1,
                    overflow = TextOverflow.Ellipsis,
                )
                Text(
                    text = stringResource(
                        R.string.shore_stats_collectible_subtitle_fmt,
                        formatRate1(estPerHour),
                        formatRate1(sharePct),
                    ),
                    style = MaterialTheme.typography.labelSmall.copy(fontFeatureSettings = "tnum"),
                    color = scheme.onSurfaceVariant,
                    maxLines = 1,
                )
            }
            Text(
                text = "×$count",
                style = MaterialTheme.typography.titleSmall.copy(fontFeatureSettings = "tnum"),
                fontWeight = FontWeight.Bold,
                color = tone.content,
            )
        }
    }
}

@Composable
private fun ShoreSessionsFeedCard(
    sessions: List<HarvestSessionRecord>,
    isSessionScope: Boolean,
    selectedSessionId: String?,
    expanded: Boolean,
    onToggleExpand: () -> Unit,
    onSelectSession: (HarvestSessionRecord) -> Unit,
    onInspectSpecies: (String) -> Unit,
) {
    val title = if (isSessionScope) {
        stringResource(R.string.shore_stats_sessions_switch_title, sessions.size)
    } else {
        stringResource(R.string.shore_stats_sessions_title)
    }
    val visible = remember(sessions, expanded) {
        if (expanded || sessions.size <= INITIAL_SESSIONS_LIMIT) sessions else sessions.take(INITIAL_SESSIONS_LIMIT)
    }
    MaaCard(title = title) {
        if (sessions.isEmpty()) {
            MaaEmptyState(
                icon = MaaIcons.History,
                title = stringResource(R.string.harvest_empty_title),
                hint = stringResource(R.string.harvest_empty_shore_hint),
                modifier = Modifier.padding(vertical = MaaDesignTokens.Spacing.md),
            )
        } else {
            Text(
                text = stringResource(R.string.shore_stats_sessions_tap_hint),
                style = MaterialTheme.typography.labelSmall,
                color = MaterialTheme.colorScheme.onSurfaceVariant,
            )
            Column(verticalArrangement = Arrangement.spacedBy(MaaDesignTokens.Spacing.sm)) {
                visible.forEach { session ->
                    ShoreSessionRecordTile(
                        session = session,
                        selected = selectedSessionId != null && session.sessionId == selectedSessionId,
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
private fun ShoreSessionRecordTile(
    session: HarvestSessionRecord,
    selected: Boolean,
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
        FishingSessionRecord.STATUS_INTERRUPTED -> R.string.fishing_stats_session_status_interrupted to palette.neutral
        else -> {
            val completedRes = if (session.rolloverSplit) {
                R.string.fishing_stats_session_status_rollover_split
            } else {
                R.string.fishing_stats_session_status_completed
            }
            completedRes to palette.info
        }
    }
    val timeText = formatSessionTime(
        startedAtMs = session.startedAtMs,
        endedAtMs = session.endedAtMs,
        rolloverSplit = session.rolloverSplit,
        singleDay = false,
    )
    val topSpecies = remember(session.speciesCounts) {
        session.speciesCounts.entries.sortedByDescending { it.value }.take(4)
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
            modifier = Modifier
                .fillMaxWidth()
                .padding(MaaDesignTokens.Spacing.md),
            verticalArrangement = Arrangement.spacedBy(MaaDesignTokens.Spacing.xs),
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
                    Box(
                        modifier = Modifier
                            .clip(RoundedCornerShape(6.dp))
                            .background(palette.info.container)
                            .padding(horizontal = 7.dp, vertical = 2.dp),
                    ) {
                        Text(
                            text = stringResource(shoreNavModeLabelRes(session.navMode)),
                            style = MaterialTheme.typography.labelSmall,
                            fontWeight = FontWeight.SemiBold,
                            color = palette.info.content,
                        )
                    }
                    Text(
                        text = timeText,
                        style = MaterialTheme.typography.labelSmall.copy(fontFeatureSettings = "tnum"),
                        color = scheme.onSurfaceVariant,
                    )
                    Box(
                        modifier = Modifier
                            .clip(RoundedCornerShape(6.dp))
                            .background(statusTone.container)
                            .padding(horizontal = 6.dp, vertical = 2.dp),
                    ) {
                        Text(
                            text = stringResource(statusRes),
                            style = MaterialTheme.typography.labelSmall,
                            fontSize = 10.sp,
                            fontWeight = FontWeight.Medium,
                            color = statusTone.content,
                        )
                    }
                }
                Text(
                    text = formatDuration(session.effectiveDurationSecs),
                    style = MaterialTheme.typography.labelMedium.copy(fontFeatureSettings = "tnum"),
                    fontWeight = FontWeight.SemiBold,
                    color = scheme.onSurface,
                )
            }

            Row(
                modifier = Modifier.fillMaxWidth(),
                verticalAlignment = Alignment.CenterVertically,
                horizontalArrangement = Arrangement.SpaceBetween,
            ) {
                Row(
                    verticalAlignment = Alignment.Bottom,
                    horizontalArrangement = Arrangement.spacedBy(4.dp),
                ) {
                    Text(
                        text = session.totalYieldCount.toString(),
                        style = MaterialTheme.typography.titleLarge.copy(fontFeatureSettings = "tnum"),
                        fontWeight = FontWeight.Bold,
                        color = scheme.onSurface,
                    )
                    Text(
                        text = stringResource(R.string.shore_stats_unit_item),
                        style = MaterialTheme.typography.labelMedium,
                        color = scheme.onSurfaceVariant,
                        modifier = Modifier.padding(bottom = 2.dp),
                    )
                }
                FlowRow(
                    horizontalArrangement = Arrangement.spacedBy(MaaDesignTokens.Spacing.xs),
                    verticalArrangement = Arrangement.spacedBy(MaaDesignTokens.Spacing.xs),
                ) {
                    MiniCountPill(
                        label = stringResource(R.string.shore_stats_pill_creature),
                        count = session.creatureCount,
                        tone = palette.info,
                    )
                    MiniCountPill(
                        label = stringResource(R.string.shore_stats_pill_shell),
                        count = session.shellsPicked,
                        tone = palette.warning,
                    )
                    MiniCountPill(
                        label = stringResource(R.string.shore_stats_pill_coral),
                        count = session.coralsPicked,
                        tone = palette.violet,
                    )
                }
            }

            if (topSpecies.isNotEmpty()) {
                FlowRow(
                    horizontalArrangement = Arrangement.spacedBy(MaaDesignTokens.Spacing.xs),
                    verticalArrangement = Arrangement.spacedBy(MaaDesignTokens.Spacing.xs),
                ) {
                    topSpecies.forEach { (name, count) ->
                        val chipShape = RoundedCornerShape(6.dp)
                        Row(
                            modifier = Modifier
                                .clip(chipShape)
                                .background(scheme.surfaceVariant.copy(alpha = 0.55f))
                                .maaClickable(shape = chipShape, onClick = { onInspectSpecies(name) })
                                .padding(horizontal = 6.dp, vertical = 2.dp),
                            verticalAlignment = Alignment.CenterVertically,
                            horizontalArrangement = Arrangement.spacedBy(4.dp),
                        ) {
                            HandbookItemIcon(
                                itemName = name,
                                size = 16.dp,
                                contentDescription = name,
                                fallback = {
                                    Box(
                                        modifier = Modifier
                                            .size(8.dp)
                                            .clip(CircleShape)
                                            .background(palette.info.content),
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
                }
            }

            Row(
                modifier = Modifier.fillMaxWidth(),
                verticalAlignment = Alignment.CenterVertically,
                horizontalArrangement = Arrangement.SpaceBetween,
            ) {
                Text(
                    text = stringResource(
                        R.string.shore_stats_session_rate_line,
                        formatRate2(session.yieldPerMinute),
                        formatRate1(session.estimatedYieldPerHour),
                        session.shoalsSwept,
                    ),
                    style = MaterialTheme.typography.labelSmall.copy(fontFeatureSettings = "tnum"),
                    color = scheme.onSurfaceVariant,
                    maxLines = 1,
                    overflow = TextOverflow.Ellipsis,
                    modifier = Modifier.weight(1f),
                )
                Row(
                    verticalAlignment = Alignment.CenterVertically,
                    horizontalArrangement = Arrangement.spacedBy(2.dp),
                ) {
                    Text(
                        text = stringResource(R.string.shore_stats_session_inspect),
                        style = MaterialTheme.typography.labelSmall,
                        fontWeight = FontWeight.SemiBold,
                        color = scheme.primary,
                    )
                    Icon(
                        imageVector = Icons.AutoMirrored.Filled.KeyboardArrowRight,
                        contentDescription = null,
                        tint = scheme.primary,
                        modifier = Modifier.size(14.dp),
                    )
                }
            }
        }
    }
}

@Composable
internal fun ShoreDeleteSessionDialog(
    session: HarvestSessionRecord?,
    onDismiss: () -> Unit,
    onConfirm: (HarvestSessionRecord) -> Unit,
) {
    if (session == null) return
    AlertDialog(
        onDismissRequest = onDismiss,
        title = { Text(stringResource(R.string.shore_stats_delete_session_title)) },
        text = { Text(stringResource(R.string.shore_stats_delete_session_message)) },
        confirmButton = {
            TextButton(onClick = { onConfirm(session) }) {
                Text(
                    text = stringResource(R.string.common_delete),
                    color = MaterialTheme.colorScheme.error,
                )
            }
        },
        dismissButton = {
            TextButton(onClick = onDismiss) {
                Text(stringResource(R.string.dialog_cancel))
            }
        },
    )
}
