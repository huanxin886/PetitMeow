package com.aliothmoon.maafw.ui.stats

import com.aliothmoon.maafw.ui.components.PetitHelpButton
import androidx.compose.animation.AnimatedVisibility
import androidx.compose.animation.animateColorAsState
import androidx.compose.animation.core.FastOutSlowInEasing
import androidx.compose.animation.core.Spring
import androidx.compose.animation.core.animateFloatAsState
import androidx.compose.animation.core.spring
import androidx.compose.animation.core.tween
import androidx.compose.foundation.BorderStroke
import androidx.compose.foundation.background
import androidx.compose.foundation.border
import androidx.compose.foundation.clickable
import androidx.compose.foundation.horizontalScroll
import androidx.compose.foundation.layout.Arrangement
import androidx.compose.foundation.layout.Box
import androidx.compose.foundation.layout.Column
import androidx.compose.foundation.layout.IntrinsicSize
import androidx.compose.foundation.layout.Row
import androidx.compose.foundation.layout.fillMaxHeight
import androidx.compose.foundation.layout.fillMaxWidth
import androidx.compose.foundation.layout.height
import androidx.compose.foundation.layout.padding
import androidx.compose.foundation.layout.size
import androidx.compose.foundation.layout.width
import androidx.compose.foundation.rememberScrollState
import androidx.compose.foundation.shape.CircleShape
import androidx.compose.foundation.shape.RoundedCornerShape
import androidx.compose.material.icons.Icons
import androidx.compose.material.icons.automirrored.filled.KeyboardArrowLeft
import androidx.compose.material.icons.outlined.PhotoLibrary
import androidx.compose.material3.ExperimentalMaterial3Api
import androidx.compose.material3.Icon
import androidx.compose.material3.IconButton
import androidx.compose.material3.MaterialTheme
import androidx.compose.material3.Surface
import androidx.compose.material3.Text
import androidx.compose.material3.TopAppBar
import androidx.compose.material3.TopAppBarDefaults
import androidx.compose.runtime.Composable
import androidx.compose.runtime.getValue
import androidx.compose.runtime.mutableIntStateOf
import androidx.compose.runtime.remember
import androidx.compose.runtime.setValue
import androidx.compose.ui.Alignment
import androidx.compose.ui.Modifier
import androidx.compose.ui.draw.clip
import androidx.compose.ui.graphics.graphicsLayer
import androidx.compose.ui.layout.onSizeChanged
import androidx.compose.ui.platform.LocalDensity
import androidx.compose.ui.res.stringResource
import androidx.compose.ui.text.font.FontWeight
import androidx.compose.ui.text.style.TextAlign
import androidx.compose.ui.text.style.TextOverflow
import androidx.compose.ui.unit.dp
import com.aliothmoon.maafw.R
import com.aliothmoon.maafw.stats.FishRarityCatalog
import com.aliothmoon.maafw.stats.FishingMode
import com.aliothmoon.maafw.stats.FishingSessionRecord
import com.aliothmoon.maafw.theme.MaaDesignTokens
import com.aliothmoon.maafw.theme.MaaIcons
import com.aliothmoon.maafw.theme.MaaTheme
import com.aliothmoon.maafw.ui.components.MaaChoiceChip
import com.aliothmoon.maafw.ui.components.MaaIconButton
import com.aliothmoon.maafw.ui.components.maaClickable
import com.aliothmoon.maafw.ui.handbook.HandbookItemIcon
import java.time.YearMonth

@OptIn(ExperimentalMaterial3Api::class)
@Composable
internal fun FishingStatsTopAppBar(
    hasActiveSession: Boolean,
    hasSessions: Boolean,
    onBack: () -> Unit,
    onRefresh: () -> Unit,
    onRequestClearAll: () -> Unit,
    onOpenLocalGallery: (() -> Unit)? = null,
) {
    TopAppBar(
        colors = TopAppBarDefaults.topAppBarColors(
            containerColor = MaterialTheme.colorScheme.background,
            titleContentColor = MaterialTheme.colorScheme.onBackground,
        ),
        title = {
            Row(
                verticalAlignment = Alignment.CenterVertically,
                horizontalArrangement = Arrangement.spacedBy(MaaDesignTokens.Spacing.sm),
            ) {
                Text(
                    text = stringResource(R.string.fishing_stats_title),
                    maxLines = 1,
                    overflow = TextOverflow.Ellipsis,
                )
                if (hasActiveSession) {
                    LiveSessionBadge()
                }
            }
        },
        navigationIcon = {
            IconButton(onClick = onBack) {
                Icon(
                    imageVector = MaaIcons.ArrowBack,
                    contentDescription = stringResource(R.string.common_back),
                )
            }
        },
        actions = {
            if (onOpenLocalGallery != null) {
                MaaIconButton(onClick = onOpenLocalGallery) {
                    Icon(
                        imageVector = Icons.Outlined.PhotoLibrary,
                        contentDescription = stringResource(R.string.gallery_screen_title),
                        modifier = Modifier.size(MaaDesignTokens.IconSize.md),
                    )
                }
            }
            MaaIconButton(onClick = onRefresh) {
                Icon(
                    imageVector = MaaIcons.Refresh,
                    contentDescription = stringResource(R.string.fishing_stats_refresh),
                    modifier = Modifier.size(MaaDesignTokens.IconSize.md),
                )
            }
            MaaIconButton(
                enabled = hasSessions,
                onClick = onRequestClearAll,
            ) {
                Icon(
                    imageVector = MaaIcons.Delete,
                    contentDescription = stringResource(R.string.fishing_stats_clear_all),
                    tint = if (hasSessions) {
                        MaterialTheme.colorScheme.error
                    } else {
                        MaterialTheme.colorScheme.onSurfaceVariant
                    },
                    modifier = Modifier.size(MaaDesignTokens.IconSize.md),
                )
            }
            PetitHelpButton(workbenchId = "harvest_stats")
        },
    )
}

@Composable
internal fun AnimatedStatsSectionTabBar(
    activeTab: StatsSectionTab,
    onSelectTab: (StatsSectionTab) -> Unit,
) {
    val tabs = StatsSectionTab.entries
    val selectedIndex = activeTab.ordinal.coerceIn(0, tabs.lastIndex)
    val density = LocalDensity.current
    val animatedIndex by animateFloatAsState(
        targetValue = selectedIndex.toFloat(),
        animationSpec = spring(
            dampingRatio = 0.85f,
            stiffness = Spring.StiffnessMediumLow,
        ),
        label = "stats_tab_indicator_index",
    )

    var trackWidthPx by remember { mutableIntStateOf(0) }

    Surface(
        modifier = Modifier.fillMaxWidth(),
        shape = RoundedCornerShape(12.dp),
        color = MaterialTheme.colorScheme.surfaceContainerHigh,
        border = BorderStroke(
            MaaDesignTokens.Separator.thickness,
            MaterialTheme.colorScheme.outline.copy(alpha = 0.45f),
        ),
    ) {
        Box(
            modifier = Modifier
                .fillMaxWidth()
                .padding(4.dp)
                .onSizeChanged { trackWidthPx = it.width }
                .horizontalScroll(rememberScrollState()),
        ) {
            val slotGap = 4.dp
            val slotCount = tabs.size.coerceAtLeast(1)
            val gapPx = with(density) { slotGap.toPx() }
            val minSlotPx = with(density) { 80.dp.toPx() }
            val fitSlotPx = ((trackWidthPx - gapPx * (slotCount - 1)) / slotCount).coerceAtLeast(0f)
            val slotWidthPx = maxOf(fitSlotPx, minSlotPx)
            val slotWidthDp = with(density) { slotWidthPx.toDp() }
            val stepPx = slotWidthPx + gapPx

            Box(modifier = Modifier.height(IntrinsicSize.Min)) {
                // GPU 平移滑块指示器，避免布局重排导致的掉帧
                if (slotWidthPx > 0f) {
                    Box(
                        modifier = Modifier
                            .width(slotWidthDp)
                            .fillMaxHeight()
                            .graphicsLayer {
                                translationX = animatedIndex * stepPx
                            }
                            .clip(RoundedCornerShape(9.dp))
                            .background(MaterialTheme.colorScheme.primary),
                    )
                }

                Row(
                    horizontalArrangement = Arrangement.spacedBy(slotGap),
                ) {
                    tabs.forEach { tab ->
                        val selected = activeTab == tab
                        val textColor by animateColorAsState(
                            targetValue = if (selected) {
                                MaterialTheme.colorScheme.onPrimary
                            } else {
                                MaterialTheme.colorScheme.onSurfaceVariant
                            },
                            animationSpec = tween(durationMillis = 180, easing = FastOutSlowInEasing),
                            label = "stats_tab_text_color",
                        )
                        Box(
                            modifier = Modifier
                                .width(slotWidthDp)
                                .clip(RoundedCornerShape(9.dp))
                                .clickable { onSelectTab(tab) }
                                .padding(vertical = 8.dp, horizontal = 4.dp),
                            contentAlignment = Alignment.Center,
                        ) {
                            Text(
                                text = stringResource(tab.labelRes),
                                style = MaterialTheme.typography.labelLarge,
                                fontWeight = if (selected) FontWeight.SemiBold else FontWeight.Medium,
                                color = textColor,
                                maxLines = 1,
                                softWrap = false,
                                overflow = TextOverflow.Ellipsis,
                            )
                        }
                    }
                }
            }
        }
    }
}

@Composable
internal fun LiveSessionBadge() {
    val tone = MaaTheme.palette.success
    Row(
        modifier = Modifier
            .clip(CircleShape)
            .background(tone.container)
            .padding(horizontal = MaaDesignTokens.Spacing.sm, vertical = MaaDesignTokens.Spacing.xxsLg),
        verticalAlignment = Alignment.CenterVertically,
        horizontalArrangement = Arrangement.spacedBy(MaaDesignTokens.Spacing.xs),
    ) {
        Box(
            modifier = Modifier
                .size(MaaDesignTokens.IconSize.dotSm)
                .clip(CircleShape)
                .background(tone.content),
        )
        Text(
            text = stringResource(R.string.fishing_stats_live_badge),
            style = MaterialTheme.typography.labelSmall,
            fontWeight = FontWeight.SemiBold,
            color = tone.content,
        )
    }
}

@Composable
internal fun ScopeControlsSection(
    range: StatsRange,
    selectedYm: YearMonth,
    canGoNextMonth: Boolean,
    selectedDayKey: String?,
    selectedMode: FishingMode?,
    availableModes: List<FishingMode>,
    selectedSession: FishingSessionRecord?,
    selectedSessionIndex: Int,
    totalSessionCandidates: Int,
    selectedSessionProfitText: String?,
    selectedSpecies: String?,
    onSelectRange: (StatsRange) -> Unit,
    onShiftMonth: (Int) -> Unit,
    onShiftSession: (Int) -> Unit,
    onSelectMode: (FishingMode?) -> Unit,
    onRequestDeleteSession: (FishingSessionRecord) -> Unit,
    onClearSpecies: () -> Unit,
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
            StatsRange.entries.forEach { item ->
                val label = if (item == StatsRange.DAY && range == StatsRange.DAY && selectedDayKey != null) {
                    selectedDayKey.substring(5)
                } else {
                    stringResource(item.labelRes)
                }
                MaaChoiceChip(
                    label = label,
                    selected = range == item,
                    onClick = { onSelectRange(item) },
                )
            }
        }

        if (range == StatsRange.SESSION) {
            // 分次模式下内嵌模式筛选胶囊，方便按「巡逻海钓 / 鱼塘 / 定点」等直接翻看各次统计
            if (availableModes.size >= 2) {
                Row(
                    modifier = Modifier
                        .fillMaxWidth()
                        .horizontalScroll(rememberScrollState()),
                    horizontalArrangement = Arrangement.spacedBy(MaaDesignTokens.Spacing.xs),
                    verticalAlignment = Alignment.CenterVertically,
                ) {
                    MaaChoiceChip(
                        label = stringResource(R.string.fishing_stats_mode_all),
                        selected = selectedMode == null,
                        onClick = { onSelectMode(null) },
                    )
                    availableModes.forEach { mode ->
                        MaaChoiceChip(
                            label = stringResource(modeLabelRes(mode)),
                            selected = selectedMode == mode,
                            onClick = { onSelectMode(mode) },
                        )
                    }
                }
            }

            // 分次切换导航条：左箭头切更早一场，右箭头切更新一场，中间显示当次序号、时间与收益摘要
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
                        val durationText = formatDuration(selectedSession.durationSecs)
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
                                    text = stringResource(modeLabelRes(selectedSession.fishingMode)),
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
                                            R.string.fishing_stats_session_nav_summary,
                                            timeText,
                                            selectedSession.catches,
                                            durationText,
                                        ),
                                    )
                                    if (selectedSessionProfitText != null) {
                                        append(" · ")
                                        append(
                                            stringResource(
                                                R.string.fishing_stats_session_profit_inline,
                                                selectedSessionProfitText,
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
                        if (selectedSession != null) {
                            MaaIconButton(onClick = { onRequestDeleteSession(selectedSession) }) {
                                Icon(
                                    imageVector = MaaIcons.Delete,
                                    contentDescription = stringResource(R.string.fishing_stats_clear_session),
                                    tint = scheme.error,
                                    modifier = Modifier.size(MaaDesignTokens.IconSize.sm),
                                )
                            }
                        }
                        MaaIconButton(
                            enabled = canGoNewer,
                            onClick = { onShiftSession(1) },
                        ) {
                            Icon(
                                imageVector = MaaIcons.KeyboardArrowRight,
                                contentDescription = stringResource(R.string.fishing_stats_next_session),
                                modifier = Modifier.size(MaaDesignTokens.IconSize.md),
                            )
                        }
                    }
                }
            }
        } else {
            Surface(
                modifier = Modifier.fillMaxWidth(),
                shape = RoundedCornerShape(style.radii.inner),
                color = innerTileContainerColor(),
                border = innerTileBorder(),
            ) {
                Row(
                    modifier = Modifier
                        .fillMaxWidth()
                        .padding(horizontal = MaaDesignTokens.Spacing.xs, vertical = MaaDesignTokens.Spacing.xxs),
                    verticalAlignment = Alignment.CenterVertically,
                    horizontalArrangement = Arrangement.SpaceBetween,
                ) {
                    MaaIconButton(onClick = { onShiftMonth(-1) }) {
                        Icon(
                            imageVector = Icons.AutoMirrored.Filled.KeyboardArrowLeft,
                            contentDescription = stringResource(R.string.fishing_stats_prev_month),
                            modifier = Modifier.size(MaaDesignTokens.IconSize.md),
                        )
                    }
                    Text(
                        text = stringResource(
                            R.string.fishing_stats_month_label,
                            selectedYm.year,
                            selectedYm.monthValue,
                        ),
                        style = MaterialTheme.typography.titleSmall.copy(fontFeatureSettings = "tnum"),
                        fontWeight = FontWeight.SemiBold,
                        color = scheme.onSurface,
                    )
                    MaaIconButton(
                        enabled = canGoNextMonth,
                        onClick = { onShiftMonth(1) },
                    ) {
                        Icon(
                            imageVector = MaaIcons.KeyboardArrowRight,
                            contentDescription = stringResource(R.string.fishing_stats_next_month),
                            modifier = Modifier.size(MaaDesignTokens.IconSize.md),
                        )
                    }
                }
            }
        }

        AnimatedVisibility(visible = selectedSpecies != null) {
            selectedSpecies?.let { fishName ->
                val rarity = remember(fishName) { FishRarityCatalog.resolveRarity(fishName) }
                val tone = rarityTone(rarity)
                Surface(
                    shape = RoundedCornerShape(style.radii.button),
                    color = scheme.primaryContainer,
                    border = BorderStroke(MaaDesignTokens.Separator.thickness, scheme.primary.copy(alpha = 0.5f)),
                    modifier = Modifier.maaClickable(
                        shape = RoundedCornerShape(style.radii.button),
                        onClick = onClearSpecies,
                    ),
                ) {
                    Row(
                        modifier = Modifier.padding(
                            horizontal = MaaDesignTokens.Spacing.md,
                            vertical = MaaDesignTokens.Spacing.xs,
                        ),
                        verticalAlignment = Alignment.CenterVertically,
                        horizontalArrangement = Arrangement.spacedBy(MaaDesignTokens.Spacing.xs),
                    ) {
                        HandbookItemIcon(
                            itemName = fishName,
                            size = 20.dp,
                            contentDescription = fishName,
                            fallback = { RarityMiniPill(rarity = rarity, tone = tone) },
                        )
                        Text(
                            text = stringResource(R.string.fishing_stats_filter_species_banner, fishName),
                            style = MaterialTheme.typography.labelMedium,
                            fontWeight = FontWeight.SemiBold,
                            color = scheme.onPrimaryContainer,
                            maxLines = 1,
                            overflow = TextOverflow.Ellipsis,
                            modifier = Modifier.weight(1f, fill = false),
                        )
                        Icon(
                            imageVector = MaaIcons.Close,
                            contentDescription = stringResource(R.string.fishing_stats_filter_clear),
                            tint = scheme.onPrimaryContainer,
                            modifier = Modifier.size(MaaDesignTokens.IconSize.sm),
                        )
                    }
                }
            }
        }
    }
}
