package com.aliothmoon.maafw.ui.stats.charts

import androidx.compose.foundation.layout.Arrangement
import androidx.compose.foundation.layout.Column
import androidx.compose.foundation.layout.fillMaxWidth
import androidx.compose.foundation.layout.padding
import androidx.compose.foundation.layout.size
import androidx.compose.foundation.rememberScrollState
import androidx.compose.foundation.shape.RoundedCornerShape
import androidx.compose.foundation.verticalScroll
import androidx.compose.material.icons.Icons
import androidx.compose.material.icons.outlined.Info
import androidx.compose.material3.AlertDialog
import androidx.compose.material3.HorizontalDivider
import androidx.compose.material3.Icon
import androidx.compose.material3.MaterialTheme
import androidx.compose.material3.Surface
import androidx.compose.material3.Text
import androidx.compose.material3.TextButton
import androidx.compose.runtime.Composable
import androidx.compose.runtime.remember
import androidx.compose.ui.Modifier
import androidx.compose.ui.res.stringResource
import androidx.compose.ui.unit.dp
import com.aliothmoon.maafw.R
import com.aliothmoon.maafw.stats.FishProfitEstimator
import com.aliothmoon.maafw.stats.FishProfitOptions
import com.aliothmoon.maafw.stats.FishingLedgerSnapshot
import com.aliothmoon.maafw.stats.FishingSessionRecord
import com.aliothmoon.maafw.theme.OpaqueTheme
import com.aliothmoon.maafw.ui.components.maaClickable
import com.aliothmoon.maafw.ui.stats.SpeciesCatalogDetailSection
import com.aliothmoon.maafw.ui.stats.SpeciesDialogHeader
import com.aliothmoon.maafw.ui.stats.SpeciesMetricRow
import com.aliothmoon.maafw.ui.stats.rememberHarvestCatalog
import java.util.Locale

/**
 * 完整鱼类信息弹窗（点击鱼图、鱼名或整张鱼卡弹出）：
 * - 头部：56.dp 真实图标 + 鱼名 + 品质徽章 + 星级 + 多语副标；
 * - 主体（可垂直滚动）：体长与特别提示、图鉴描述、出没条件与来源、1★/2★/3★ 回收售价与个人捕获统计；
 * - 底部：关闭按钮与「按此鱼筛选 / 取消鱼种筛选」快捷切换按钮。
 */
@Composable
internal fun FishPriceDetailDialog(
    data: FishPriceCardData,
    isFiltered: Boolean = false,
    onToggleFilter: (() -> Unit)? = null,
    onDismiss: () -> Unit,
) {
    val spec = data.speciesSpec

    OpaqueTheme {
        AlertDialog(
            onDismissRequest = onDismiss,
            title = {
                SpeciesDialogHeader(
                    itemName = data.name,
                    titleText = data.name,
                    rarity = data.rarity,
                    rank = spec?.rank ?: 0,
                    nameTw = spec?.nameTw.orEmpty(),
                    nameEn = spec?.nameEn.orEmpty(),
                    iconSize = 56.dp,
                )
            },
            text = {
                Column(
                    modifier = Modifier
                        .fillMaxWidth()
                        .verticalScroll(rememberScrollState()),
                    verticalArrangement = Arrangement.spacedBy(10.dp),
                ) {
                    if (spec != null) {
                        SpeciesCatalogDetailSection(spec = spec)
                        HorizontalDivider()
                    }

                    if (data.priceEntry != null) {
                        SpeciesMetricRow(
                            label = stringResource(R.string.stats_chart_price_stars_label),
                            value = stringResource(
                                R.string.stats_chart_price_stars_fmt,
                                data.priceEntry.star1Price,
                                data.priceEntry.star2Price,
                                data.priceEntry.star3Price,
                            ),
                        )
                        data.expectedUnitPrice?.let { expected ->
                            SpeciesMetricRow(
                                label = stringResource(R.string.stats_chart_price_expected_label),
                                value = String.format(Locale.US, "%.1f", expected),
                            )
                        }
                        SpeciesMetricRow(
                            label = stringResource(R.string.stats_chart_price_soup_label),
                            value = stringResource(
                                if (data.priceEntry.canSoup) {
                                    R.string.stats_chart_price_soup_yes
                                } else {
                                    R.string.stats_chart_price_soup_no
                                },
                            ),
                        )
                    } else {
                        Text(
                            text = stringResource(R.string.stats_chart_price_unavailable),
                            style = MaterialTheme.typography.bodySmall,
                            color = MaterialTheme.colorScheme.onSurfaceVariant,
                        )
                    }

                    HorizontalDivider()

                    SpeciesMetricRow(
                        label = stringResource(R.string.stats_chart_price_session_count_label),
                        value = stringResource(
                            R.string.stats_chart_price_split_count_fmt,
                            data.sessionNormal,
                            data.sessionRadiant,
                        ),
                    )
                    SpeciesMetricRow(
                        label = stringResource(R.string.stats_chart_price_today_count_label),
                        value = stringResource(
                            R.string.stats_chart_price_split_count_fmt,
                            data.todayNormal,
                            data.todayRadiant,
                        ),
                    )
                    SpeciesMetricRow(
                        label = stringResource(R.string.stats_chart_price_all_count_label),
                        value = stringResource(
                            R.string.stats_chart_price_split_count_fmt,
                            (data.allTimeTotal - data.allTimeRadiant).coerceAtLeast(0),
                            data.allTimeRadiant,
                        ),
                    )
                }
            },
            confirmButton = {
                TextButton(onClick = onDismiss) {
                    Text(stringResource(R.string.stats_chart_price_close))
                }
            },
            dismissButton = onToggleFilter?.let { toggle ->
                {
                    TextButton(onClick = toggle) {
                        Text(
                            text = stringResource(
                                if (isFiltered) {
                                    R.string.fish_detail_clear_filter_action
                                } else {
                                    R.string.fish_detail_filter_action
                                },
                            ),
                        )
                    }
                }
            },
        )
    }
}

@Composable
internal fun FishPriceDetailDialogHost(
    inspectedFishName: String?,
    rawSnapshot: FishingLedgerSnapshot,
    selectedSession: FishingSessionRecord?,
    todayKey: String,
    profitEstimator: FishProfitEstimator,
    profitOptions: FishProfitOptions,
    selectedSpecies: String? = null,
    onToggleFilter: ((String) -> Unit)? = null,
    onDismiss: () -> Unit,
) {
    if (inspectedFishName == null) return
    val catalog = rememberHarvestCatalog()
    val cardData = remember(
        inspectedFishName,
        rawSnapshot,
        selectedSession,
        todayKey,
        profitEstimator,
        profitOptions,
        catalog,
    ) {
        FishingStatsChartCalculator.buildFishPriceCardData(
            fishName = inspectedFishName,
            rawSnapshot = rawSnapshot,
            currentSession = selectedSession ?: rawSnapshot.allSessions.firstOrNull(),
            todayKey = todayKey,
            estimator = profitEstimator,
            options = profitOptions,
            catalog = catalog,
        )
    }
    val isFiltered = selectedSpecies != null &&
        (selectedSpecies == cardData.name || selectedSpecies == inspectedFishName)
    val toggleTarget = if (isFiltered) selectedSpecies else cardData.name
    FishPriceDetailDialog(
        data = cardData,
        isFiltered = isFiltered,
        onToggleFilter = onToggleFilter?.let { toggle ->
            {
                toggle(toggleTarget)
                onDismiss()
            }
        },
        onDismiss = onDismiss,
    )
}

@Composable
internal fun FishPriceInfoButton(onClick: () -> Unit) {
    val scheme = MaterialTheme.colorScheme
    Surface(
        modifier = Modifier.maaClickable(
            shape = RoundedCornerShape(4.dp),
            onClick = onClick,
        ),
        shape = RoundedCornerShape(4.dp),
        color = scheme.primaryContainer.copy(alpha = 0.55f),
    ) {
        Icon(
            imageVector = Icons.Outlined.Info,
            contentDescription = stringResource(R.string.stats_chart_price_stars_label),
            tint = scheme.primary,
            modifier = Modifier
                .padding(horizontal = 5.dp, vertical = 2.dp)
                .size(13.dp),
        )
    }
}
