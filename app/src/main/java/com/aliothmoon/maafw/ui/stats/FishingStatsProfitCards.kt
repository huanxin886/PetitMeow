package com.aliothmoon.maafw.ui.stats

import androidx.compose.animation.AnimatedVisibility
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
import androidx.compose.foundation.layout.width
import androidx.compose.foundation.rememberScrollState
import androidx.compose.foundation.shape.CircleShape
import androidx.compose.foundation.shape.RoundedCornerShape
import androidx.compose.material3.HorizontalDivider
import androidx.compose.material3.MaterialTheme
import androidx.compose.material3.Surface
import androidx.compose.material3.Text
import androidx.compose.material3.TextButton
import androidx.compose.runtime.Composable
import androidx.compose.ui.Alignment
import androidx.compose.ui.Modifier
import androidx.compose.ui.draw.clip
import androidx.compose.ui.res.stringResource
import androidx.compose.ui.text.font.FontWeight
import androidx.compose.ui.text.style.TextOverflow
import androidx.compose.ui.unit.dp
import androidx.compose.ui.unit.sp
import com.aliothmoon.maafw.R
import com.aliothmoon.maafw.stats.FishProfitEstimate
import com.aliothmoon.maafw.stats.FishProfitEstimator
import com.aliothmoon.maafw.stats.FishingLedgerSnapshot
import com.aliothmoon.maafw.stats.RadiantPolicy
import com.aliothmoon.maafw.stats.SoupProficiencyTier
import com.aliothmoon.maafw.stats.SoupScope
import com.aliothmoon.maafw.stats.calcSharePct
import com.aliothmoon.maafw.theme.MaaDesignTokens
import com.aliothmoon.maafw.theme.MaaTheme
import com.aliothmoon.maafw.theme.MaaTone
import com.aliothmoon.maafw.ui.components.MaaCard
import com.aliothmoon.maafw.ui.components.MaaChoiceChip
import com.aliothmoon.maafw.ui.components.MaaFlatLedgerSection

@Composable
internal fun RarityDistributionCard(snapshot: FishingLedgerSnapshot) {
    val palette = MaaTheme.palette
    val scheme = MaterialTheme.colorScheme
    val isArc = MaaTheme.style.isArcFlatLedger
    val total = snapshot.totalCatches
    val segments = listOf(
        Triple(R.string.fishing_stats_rarity_gold, snapshot.goldRarityCatches, palette.warning),
        Triple(R.string.fishing_stats_rarity_purple, snapshot.purpleRarityCatches, palette.violet),
        Triple(R.string.fishing_stats_rarity_normal, snapshot.normalRarityCatches, palette.info),
        Triple(R.string.fishing_stats_rarity_unknown, snapshot.unknownRarityCatches, palette.neutral),
    )
    val content: @Composable androidx.compose.foundation.layout.ColumnScope.() -> Unit = {
        // 横向比例堆叠条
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
                                    .size(if (isArc) MaaDesignTokens.IconSize.dotSm else MaaDesignTokens.IconSize.dotMd)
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
                                fontWeight = if (isArc) FontWeight.Medium else FontWeight.SemiBold,
                                color = scheme.onSurface,
                                maxLines = 1,
                            )
                        }
                    }
                }
            }
        }

        if (snapshot.radiantCatches > 0 || snapshot.newCatches > 0) {
            Text(
                text = stringResource(
                    R.string.fishing_stats_rarity_extra_summary,
                    snapshot.radiantCatches,
                    snapshot.newCatches,
                ),
                style = MaterialTheme.typography.labelSmall.copy(fontFeatureSettings = "tnum"),
                color = scheme.onSurfaceVariant,
            )
        }
    }

    if (isArc) {
        MaaFlatLedgerSection(
            title = stringResource(R.string.fishing_stats_rarity_title),
            showTopDivider = true,
            showBottomDivider = true,
            content = content,
        )
    } else {
        MaaCard(title = stringResource(R.string.fishing_stats_rarity_title), content = content)
    }
}

@OptIn(ExperimentalLayoutApi::class)
@Composable
internal fun ProfitEstimateCard(
    estimate: FishProfitEstimate,
    weightPreset: StarWeightPreset,
    soupTier: SoupProficiencyTier,
    soupScope: SoupScope,
    radiantPolicy: RadiantPolicy,
    optionsExpanded: Boolean,
    onToggleOptions: () -> Unit,
    onSelectWeightPreset: (StarWeightPreset) -> Unit,
    onSelectSoupTier: (SoupProficiencyTier) -> Unit,
    onSelectSoupScope: (SoupScope) -> Unit,
    onSelectRadiantPolicy: (RadiantPolicy) -> Unit,
) {
    val scheme = MaterialTheme.colorScheme
    val palette = MaaTheme.palette
    val style = MaaTheme.style
    val radiantTone = radiantTone()
    val tileShape = RoundedCornerShape(style.radii.inner)

    MaaCard(
        title = stringResource(R.string.fishing_stats_profit_title),
        trailing = {
            Row(
                verticalAlignment = Alignment.CenterVertically,
                horizontalArrangement = Arrangement.spacedBy(MaaDesignTokens.Spacing.xs),
            ) {
                Box(
                    modifier = Modifier
                        .clip(RoundedCornerShape(4.dp))
                        .background(palette.info.container)
                        .padding(horizontal = 6.dp, vertical = 2.dp),
                ) {
                    Text(
                        text = stringResource(R.string.fishing_stats_profit_badge_estimate),
                        style = MaterialTheme.typography.labelSmall.copy(
                            fontSize = if (style.isArcFlatLedger) 12.sp else 10.sp,
                        ),
                        fontWeight = FontWeight.SemiBold,
                        color = palette.info.content,
                        maxLines = 1,
                    )
                }
                TextButton(
                    onClick = onToggleOptions,
                    contentPadding = PaddingValues(horizontal = MaaDesignTokens.Spacing.xs, vertical = 0.dp),
                ) {
                    Text(
                        text = stringResource(
                            if (optionsExpanded) {
                                R.string.fishing_stats_profit_options_toggle_hide
                            } else {
                                R.string.fishing_stats_profit_options_toggle_show
                            },
                        ),
                        style = MaterialTheme.typography.labelMedium,
                    )
                }
            }
        },
    ) {
        if (!estimate.hasPricedData) {
            Text(
                text = stringResource(R.string.fishing_stats_profit_empty_priced),
                style = MaterialTheme.typography.bodySmall,
                color = scheme.onSurfaceVariant,
            )
        } else {
            Row(
                modifier = Modifier
                    .fillMaxWidth()
                    .height(IntrinsicSize.Max),
                horizontalArrangement = Arrangement.spacedBy(MaaDesignTokens.Spacing.sm),
            ) {
                Surface(
                    modifier = Modifier
                        .weight(1f)
                        .fillMaxHeight(),
                    shape = tileShape,
                    color = scheme.primaryContainer.copy(alpha = if (isDarkSurface()) 0.36f else 0.45f),
                    border = if (style.isArcFlatLedger) {
                        innerTileBorder()
                    } else {
                        BorderStroke(
                            width = MaaDesignTokens.Separator.thickness,
                            color = scheme.primary.copy(alpha = 0.35f),
                        )
                    },
                ) {
                    Column(
                        modifier = Modifier.padding(MaaDesignTokens.Spacing.md),
                        verticalArrangement = Arrangement.spacedBy(MaaDesignTokens.Spacing.xxsLg),
                    ) {
                        Text(
                            text = stringResource(R.string.fishing_stats_profit_main_label),
                            style = MaterialTheme.typography.labelSmall,
                            fontWeight = FontWeight.SemiBold,
                            color = scheme.primary,
                            maxLines = 1,
                        )
                        Row(
                            verticalAlignment = Alignment.Bottom,
                            horizontalArrangement = Arrangement.spacedBy(MaaDesignTokens.Spacing.xs),
                        ) {
                            Text(
                                text = FishProfitEstimator.formatCoins(estimate.estimatedCoins),
                                style = MaterialTheme.typography.headlineSmall.copy(fontFeatureSettings = "tnum"),
                                fontWeight = FontWeight.Bold,
                                color = scheme.onSurface,
                                maxLines = 1,
                                overflow = TextOverflow.Ellipsis,
                            )
                            Text(
                                text = stringResource(R.string.fishing_stats_profit_unit_coins),
                                style = MaterialTheme.typography.labelSmall,
                                color = scheme.onSurfaceVariant,
                                modifier = Modifier.padding(bottom = 3.dp),
                            )
                        }
                        Text(
                            text = stringResource(
                                R.string.fishing_stats_profit_direct_sell_fmt,
                                FishProfitEstimator.formatCoins(estimate.directSellCoins),
                            ),
                            style = MaterialTheme.typography.labelSmall.copy(fontFeatureSettings = "tnum"),
                            color = scheme.onSurfaceVariant,
                            maxLines = 1,
                            overflow = TextOverflow.Ellipsis,
                        )
                        Text(
                            text = stringResource(
                                R.string.fishing_stats_profit_range_fmt,
                                FishProfitEstimator.formatCoinsRange(estimate.minCoins, estimate.maxCoins),
                            ),
                            style = MaterialTheme.typography.labelSmall.copy(fontFeatureSettings = "tnum"),
                            color = scheme.onSurfaceVariant,
                            maxLines = 1,
                            overflow = TextOverflow.Ellipsis,
                        )
                    }
                }

                Surface(
                    modifier = Modifier
                        .weight(1f)
                        .fillMaxHeight(),
                    shape = tileShape,
                    color = innerTileContainerColor(),
                    border = innerTileBorder(),
                ) {
                    Column(
                        modifier = Modifier.padding(MaaDesignTokens.Spacing.md),
                        verticalArrangement = Arrangement.spacedBy(MaaDesignTokens.Spacing.xxsLg),
                    ) {
                        Text(
                            text = stringResource(R.string.fishing_stats_profit_soup_title),
                            style = MaterialTheme.typography.labelSmall,
                            color = scheme.onSurfaceVariant,
                            maxLines = 1,
                        )
                        if (estimate.soupPotCount > 0) {
                            Text(
                                text = stringResource(
                                    R.string.fishing_stats_profit_soup_pots_fmt,
                                    estimate.soupPotCount,
                                    estimate.soupCookedFishCount,
                                    estimate.soupEligibleCount,
                                ),
                                style = MaterialTheme.typography.titleSmall.copy(fontFeatureSettings = "tnum"),
                                fontWeight = FontWeight.Bold,
                                color = scheme.onSurface,
                                maxLines = 2,
                                overflow = TextOverflow.Ellipsis,
                            )
                            Text(
                                text = stringResource(
                                    R.string.fishing_stats_profit_soup_bonus_fmt,
                                    FishProfitEstimator.formatCoins(estimate.soupBonusCoins),
                                ),
                                style = MaterialTheme.typography.labelSmall.copy(fontFeatureSettings = "tnum"),
                                fontWeight = FontWeight.SemiBold,
                                color = palette.success.content,
                                maxLines = 1,
                                overflow = TextOverflow.Ellipsis,
                            )
                        } else {
                            Text(
                                text = stringResource(R.string.fishing_stats_profit_soup_none),
                                style = MaterialTheme.typography.bodySmall,
                                color = scheme.onSurfaceVariant,
                            )
                        }
                    }
                }
            }
        }

        FlowRow(
            horizontalArrangement = Arrangement.spacedBy(MaaDesignTokens.Spacing.xs),
            verticalArrangement = Arrangement.spacedBy(MaaDesignTokens.Spacing.xs),
        ) {
            ProfitSummaryPill(
                text = stringResource(R.string.fishing_stats_profit_priced_pill_fmt, estimate.pricedCount),
                tone = palette.success,
            )
            if (estimate.unpricedCount > 0) {
                ProfitSummaryPill(
                    text = stringResource(R.string.fishing_stats_profit_unpriced_pill_fmt, estimate.unpricedCount),
                    tone = palette.warning,
                )
            }
            if (estimate.excludedRadiantCount > 0) {
                ProfitSummaryPill(
                    text = stringResource(
                        R.string.fishing_stats_profit_radiant_kept_pill_fmt,
                        estimate.excludedRadiantCount,
                    ),
                    tone = radiantTone,
                )
            }
            if (estimate.radiantSoldCount > 0) {
                ProfitSummaryPill(
                    text = stringResource(
                        R.string.fishing_stats_profit_radiant_sold_pill_fmt,
                        estimate.radiantSoldCount,
                    ),
                    tone = palette.violet,
                )
            }
        }

        AnimatedVisibility(visible = optionsExpanded) {
            Column(
                modifier = Modifier.padding(top = MaaDesignTokens.Spacing.xs),
                verticalArrangement = Arrangement.spacedBy(MaaDesignTokens.Spacing.xs),
            ) {
                HorizontalDivider(color = scheme.outlineVariant.copy(alpha = 0.5f))
                Text(
                    text = stringResource(R.string.fishing_stats_profit_star_weights_label),
                    style = MaterialTheme.typography.labelSmall,
                    color = scheme.onSurfaceVariant,
                )
                Row(
                    modifier = Modifier
                        .fillMaxWidth()
                        .horizontalScroll(rememberScrollState()),
                    horizontalArrangement = Arrangement.spacedBy(MaaDesignTokens.Spacing.xs),
                ) {
                    StarWeightPreset.entries.forEach { preset ->
                        MaaChoiceChip(
                            label = stringResource(preset.labelRes),
                            selected = weightPreset == preset,
                            onClick = { onSelectWeightPreset(preset) },
                        )
                    }
                }

                Text(
                    text = stringResource(R.string.fishing_stats_profit_soup_tier_label),
                    style = MaterialTheme.typography.labelSmall,
                    color = scheme.onSurfaceVariant,
                )
                Row(
                    modifier = Modifier
                        .fillMaxWidth()
                        .horizontalScroll(rememberScrollState()),
                    horizontalArrangement = Arrangement.spacedBy(MaaDesignTokens.Spacing.xs),
                ) {
                    SoupProficiencyTier.entries.forEach { tier ->
                        MaaChoiceChip(
                            label = "${tier.multiplier}x",
                            selected = soupTier == tier,
                            onClick = { onSelectSoupTier(tier) },
                        )
                    }
                }

                FlowRow(
                    horizontalArrangement = Arrangement.spacedBy(MaaDesignTokens.Spacing.xs),
                    verticalArrangement = Arrangement.spacedBy(MaaDesignTokens.Spacing.xs),
                ) {
                    MaaChoiceChip(
                        label = stringResource(R.string.fishing_stats_profit_soup_scope_normal),
                        selected = soupScope == SoupScope.NORMAL_ONLY,
                        onClick = { onSelectSoupScope(SoupScope.NORMAL_ONLY) },
                    )
                    MaaChoiceChip(
                        label = stringResource(R.string.fishing_stats_profit_soup_scope_all),
                        selected = soupScope == SoupScope.ALL_ELIGIBLE,
                        onClick = { onSelectSoupScope(SoupScope.ALL_ELIGIBLE) },
                    )
                    MaaChoiceChip(
                        label = stringResource(R.string.fishing_stats_profit_radiant_keep),
                        selected = radiantPolicy == RadiantPolicy.KEEP,
                        onClick = { onSelectRadiantPolicy(RadiantPolicy.KEEP) },
                    )
                    MaaChoiceChip(
                        label = stringResource(R.string.fishing_stats_profit_radiant_sell3),
                        selected = radiantPolicy == RadiantPolicy.SELL_STAR3,
                        onClick = { onSelectRadiantPolicy(RadiantPolicy.SELL_STAR3) },
                    )
                }
            }
        }

        Text(
            text = stringResource(R.string.fishing_stats_profit_disclaimer),
            style = MaterialTheme.typography.labelSmall,
            color = scheme.onSurfaceVariant,
        )
    }
}

@Composable
internal fun ProfitSummaryPill(
    text: String,
    tone: MaaTone,
) {
    Box(
        modifier = Modifier
            .clip(RoundedCornerShape(5.dp))
            .background(tone.container)
            .padding(horizontal = 6.dp, vertical = 2.dp),
    ) {
        Text(
            text = text,
            style = MaterialTheme.typography.labelSmall.copy(
                fontSize = 10.sp,
                fontFeatureSettings = "tnum",
            ),
            fontWeight = FontWeight.SemiBold,
            color = tone.content,
            maxLines = 1,
        )
    }
}
