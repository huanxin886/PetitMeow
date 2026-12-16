package com.aliothmoon.maafw.ui.stats.charts

import androidx.compose.foundation.layout.Arrangement
import androidx.compose.foundation.layout.Column
import androidx.compose.foundation.layout.Row
import androidx.compose.foundation.layout.fillMaxWidth
import androidx.compose.material3.AlertDialog
import androidx.compose.material3.HorizontalDivider
import androidx.compose.material3.MaterialTheme
import androidx.compose.material3.Text
import androidx.compose.material3.TextButton
import androidx.compose.runtime.Composable
import androidx.compose.ui.Alignment
import androidx.compose.ui.Modifier
import androidx.compose.ui.res.stringResource
import androidx.compose.ui.text.font.FontFamily
import androidx.compose.ui.text.font.FontWeight
import androidx.compose.ui.unit.dp
import com.aliothmoon.maafw.R
import com.aliothmoon.maafw.stats.FishRarity
import com.aliothmoon.maafw.theme.MaaTheme
import com.aliothmoon.maafw.theme.OpaqueTheme
import com.aliothmoon.maafw.ui.components.MaaToneBadge
import java.util.Locale

/**
 * 鱼种单价与捕获明细弹窗卡片（点击鱼名弹出）：
 * 展示 1★/2★/3★ 回收单价、品质、可入时鱼汤标记，以及本场与今日普通/焕彩捕获计数。
 */
@Composable
internal fun FishPriceDetailDialog(
    data: FishPriceCardData,
    onDismiss: () -> Unit,
) {
    val rarityLabel = stringResource(
        when (data.rarity) {
            FishRarity.GOLD -> R.string.fishing_stats_species_tab_gold
            FishRarity.PURPLE -> R.string.fishing_stats_species_tab_purple
            FishRarity.NORMAL -> R.string.fishing_stats_species_tab_normal
            FishRarity.UNKNOWN -> R.string.stats_chart_price_unknown_rarity
        },
    )
    val rarityTone = when (data.rarity) {
        FishRarity.GOLD -> MaaTheme.palette.warning
        FishRarity.PURPLE -> MaaTheme.palette.info
        FishRarity.NORMAL -> MaaTheme.palette.neutral
        FishRarity.UNKNOWN -> MaaTheme.palette.neutral
    }

    OpaqueTheme {
        AlertDialog(
            onDismissRequest = onDismiss,
            title = {
                Row(
                    verticalAlignment = Alignment.CenterVertically,
                    horizontalArrangement = Arrangement.spacedBy(8.dp),
                ) {
                    Text(
                        text = data.name,
                        style = MaterialTheme.typography.titleMedium,
                        fontWeight = FontWeight.SemiBold,
                    )
                    MaaToneBadge(text = rarityLabel, tone = rarityTone)
                }
            },
            text = {
                Column(
                    modifier = Modifier.fillMaxWidth(),
                    verticalArrangement = Arrangement.spacedBy(10.dp),
                ) {
                    if (data.priceEntry != null) {
                        PriceRow(
                            label = stringResource(R.string.stats_chart_price_stars_label),
                            value = stringResource(
                                R.string.stats_chart_price_stars_fmt,
                                data.priceEntry.star1Price,
                                data.priceEntry.star2Price,
                                data.priceEntry.star3Price,
                            ),
                        )
                        data.expectedUnitPrice?.let { expected ->
                            PriceRow(
                                label = stringResource(R.string.stats_chart_price_expected_label),
                                value = String.format(Locale.US, "%.1f", expected),
                            )
                        }
                        PriceRow(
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

                    PriceRow(
                        label = stringResource(R.string.stats_chart_price_session_count_label),
                        value = stringResource(
                            R.string.stats_chart_price_split_count_fmt,
                            data.sessionNormal,
                            data.sessionRadiant,
                        ),
                    )
                    PriceRow(
                        label = stringResource(R.string.stats_chart_price_today_count_label),
                        value = stringResource(
                            R.string.stats_chart_price_split_count_fmt,
                            data.todayNormal,
                            data.todayRadiant,
                        ),
                    )
                    PriceRow(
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
        )
    }
}

@Composable
private fun PriceRow(label: String, value: String) {
    Row(
        modifier = Modifier.fillMaxWidth(),
        horizontalArrangement = Arrangement.SpaceBetween,
        verticalAlignment = Alignment.CenterVertically,
    ) {
        Text(
            text = label,
            style = MaterialTheme.typography.bodySmall,
            color = MaterialTheme.colorScheme.onSurfaceVariant,
        )
        Text(
            text = value,
            style = MaterialTheme.typography.bodyMedium,
            fontFamily = FontFamily.Monospace,
            fontWeight = FontWeight.Medium,
            color = MaterialTheme.colorScheme.onSurface,
        )
    }
}
