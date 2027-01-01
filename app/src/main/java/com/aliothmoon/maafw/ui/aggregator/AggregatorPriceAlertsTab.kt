package com.aliothmoon.maafw.ui.aggregator

import androidx.compose.foundation.layout.Arrangement
import androidx.compose.foundation.layout.Column
import androidx.compose.foundation.layout.PaddingValues
import androidx.compose.foundation.layout.Row
import androidx.compose.foundation.layout.Spacer
import androidx.compose.foundation.layout.fillMaxSize
import androidx.compose.foundation.layout.fillMaxWidth
import androidx.compose.foundation.layout.padding
import androidx.compose.foundation.layout.size
import androidx.compose.foundation.layout.width
import androidx.compose.foundation.lazy.LazyColumn
import androidx.compose.foundation.lazy.items
import androidx.compose.foundation.shape.RoundedCornerShape
import androidx.compose.material.icons.Icons
import androidx.compose.material.icons.outlined.Add
import androidx.compose.material.icons.outlined.NotificationsActive
import androidx.compose.material.icons.outlined.NotificationsOff
import androidx.compose.material.icons.outlined.Remove
import androidx.compose.material.icons.outlined.Settings
import androidx.compose.material3.CircularProgressIndicator
import androidx.compose.material3.HorizontalDivider
import androidx.compose.material3.Icon
import androidx.compose.material3.IconButton
import androidx.compose.material3.MaterialTheme
import androidx.compose.material3.Surface
import androidx.compose.material3.Text
import androidx.compose.runtime.Composable
import androidx.compose.ui.Alignment
import androidx.compose.ui.Modifier
import androidx.compose.ui.res.stringResource
import androidx.compose.ui.text.font.FontWeight
import androidx.compose.ui.unit.Dp
import androidx.compose.ui.unit.dp
import com.aliothmoon.maafw.R
import com.aliothmoon.maafw.aggregator.AggregatorDataCatalog
import com.aliothmoon.maafw.theme.MaaDesignTokens
import com.aliothmoon.maafw.theme.MaaTheme
import com.aliothmoon.maafw.ui.components.MaaButton
import com.aliothmoon.maafw.ui.components.MaaCard
import com.aliothmoon.maafw.ui.components.MaaOutlinedButton
import com.aliothmoon.maafw.ui.components.MaaSwitch
import com.aliothmoon.maafw.ui.components.MaaSwitchRow
import com.aliothmoon.maafw.ui.components.MaaToneBadge

/**
 * 菜价目标提醒面板：
 * - 总开关明确默认关闭（`enabled = false`），绝不后台静默联网；
 * - 按 17 种作物配置目标收购价阈值，支持手动「立即检查当前菜价」并一键拜访命中高价卖家。
 */
@Composable
internal fun AggregatorPriceAlertsTab(
    state: AggregatorPriceAlertsUiState,
    pagePad: Dp,
    onToggleMaster: (Boolean) -> Unit,
    onUpsertRule: (crop: String, targetPrice: Int, enabled: Boolean) -> Unit,
    onRemoveRule: (crop: String) -> Unit,
    onCheckNow: () -> Unit,
    onOpenNotificationSettings: (() -> Unit)?,
    onCopyStarCode: (String) -> Unit,
    onVisitStarCode: (String) -> Unit,
) {
    val palette = MaaTheme.palette
    val rulesByCrop = state.state.rules.associateBy { it.crop }
    val activeRulesCount = state.state.rules.count { it.enabled }

    LazyColumn(
        modifier = Modifier.fillMaxSize(),
        contentPadding = PaddingValues(
            start = pagePad,
            end = pagePad,
            top = MaaDesignTokens.Spacing.xs,
            bottom = MaaDesignTokens.Spacing.xl,
        ),
        verticalArrangement = Arrangement.spacedBy(MaaDesignTokens.Spacing.md),
    ) {
        item(key = "alerts_master_card") {
            MaaCard(
                title = stringResource(R.string.agg_alerts_master_title),
                trailing = {
                    MaaToneBadge(
                        text = stringResource(
                            if (state.state.enabled) R.string.agg_alerts_master_on_badge else R.string.agg_alerts_master_off_badge,
                        ),
                        tone = if (state.state.enabled) palette.success else palette.neutral,
                        icon = if (state.state.enabled) Icons.Outlined.NotificationsActive else Icons.Outlined.NotificationsOff,
                    )
                },
            ) {
                Text(
                    text = stringResource(R.string.agg_alerts_master_desc),
                    style = MaterialTheme.typography.bodySmall,
                    color = MaterialTheme.colorScheme.onSurfaceVariant,
                )
                MaaSwitchRow(
                    label = stringResource(R.string.agg_alerts_master_title),
                    checked = state.state.enabled,
                    onCheckedChange = onToggleMaster,
                )
                Row(
                    modifier = Modifier.fillMaxWidth(),
                    horizontalArrangement = Arrangement.spacedBy(8.dp),
                    verticalAlignment = Alignment.CenterVertically,
                ) {
                    MaaButton(
                        onClick = onCheckNow,
                        enabled = !state.checking,
                        modifier = Modifier.weight(1f),
                    ) {
                        if (state.checking) {
                            CircularProgressIndicator(
                                modifier = Modifier.size(16.dp),
                                strokeWidth = 2.dp,
                                color = MaterialTheme.colorScheme.onPrimary,
                            )
                            Spacer(Modifier.width(8.dp))
                            Text(text = stringResource(R.string.agg_alerts_checking))
                        } else {
                            Icon(Icons.Outlined.NotificationsActive, contentDescription = null, modifier = Modifier.size(16.dp))
                            Spacer(Modifier.width(6.dp))
                            Text(text = stringResource(R.string.agg_alerts_check_now))
                        }
                    }
                    if (onOpenNotificationSettings != null) {
                        MaaOutlinedButton(onClick = onOpenNotificationSettings) {
                            Icon(Icons.Outlined.Settings, contentDescription = null, modifier = Modifier.size(16.dp))
                            Spacer(Modifier.width(4.dp))
                            Text(text = stringResource(R.string.agg_alerts_open_notify_settings))
                        }
                    }
                }
                if (state.checkedWithMasterOff && state.lastCheckedAtMs > 0L) {
                    Surface(
                        color = MaterialTheme.colorScheme.surfaceVariant.copy(alpha = 0.6f),
                        shape = RoundedCornerShape(MaaTheme.style.radii.inner),
                        modifier = Modifier.fillMaxWidth(),
                    ) {
                        Text(
                            text = stringResource(R.string.agg_alerts_master_off_check_note),
                            style = MaterialTheme.typography.labelSmall,
                            color = MaterialTheme.colorScheme.onSurfaceVariant,
                            modifier = Modifier.padding(horizontal = 10.dp, vertical = 6.dp),
                        )
                    }
                }
            }
        }

        if (state.lastHits.isNotEmpty()) {
            item(key = "alerts_hits_card") {
                MaaCard(
                    title = stringResource(R.string.agg_alerts_hits_title_fmt, state.lastHits.size),
                ) {
                    Column(verticalArrangement = Arrangement.spacedBy(8.dp)) {
                        state.lastHits.forEachIndexed { idx, hit ->
                            if (idx > 0) {
                                HorizontalDivider(color = MaterialTheme.colorScheme.outlineVariant.copy(alpha = 0.45f))
                            }
                            Column(verticalArrangement = Arrangement.spacedBy(4.dp)) {
                                Text(
                                    text = stringResource(
                                        R.string.agg_alerts_hit_detail_fmt,
                                        hit.crop,
                                        hit.matchedPrice,
                                        hit.targetPrice,
                                    ),
                                    style = MaterialTheme.typography.bodyMedium,
                                    fontWeight = FontWeight.SemiBold,
                                    color = palette.success.content,
                                )
                                if (hit.starCode.isNotBlank()) {
                                    StarCodeActionRow(
                                        starCode = hit.starCode,
                                        onCopy = { onCopyStarCode(hit.starCode) },
                                        onVisit = { onVisitStarCode(hit.starCode) },
                                    )
                                }
                            }
                        }
                    }
                }
            }
        }

        item(key = "alerts_rules_header") {
            Text(
                text = stringResource(
                    R.string.agg_alerts_rules_title_fmt,
                    activeRulesCount,
                    AggregatorDataCatalog.DEFAULT_VEGETABLE_CROPS.size,
                ),
                style = MaterialTheme.typography.titleSmall,
                fontWeight = FontWeight.SemiBold,
                color = MaterialTheme.colorScheme.onSurfaceVariant,
            )
        }

        items(
            items = AggregatorDataCatalog.DEFAULT_VEGETABLE_CROPS,
            key = { it },
        ) { crop ->
            val range = AggregatorDataCatalog.cropPriceRange(crop)
            val basePrice = AggregatorDataCatalog.cropBasePrice(crop)
            val rule = rulesByCrop[crop]
            val isEnabled = rule?.enabled == true
            val currentTarget = rule?.targetPrice ?: range.last

            MaaCard {
                Row(
                    modifier = Modifier.fillMaxWidth(),
                    verticalAlignment = Alignment.CenterVertically,
                    horizontalArrangement = Arrangement.spacedBy(8.dp),
                ) {
                    Column(modifier = Modifier.weight(1f), verticalArrangement = Arrangement.spacedBy(2.dp)) {
                        Text(
                            text = crop,
                            style = MaterialTheme.typography.titleSmall,
                            fontWeight = FontWeight.SemiBold,
                        )
                        Text(
                            text = stringResource(
                                R.string.agg_alerts_crop_range_fmt,
                                range.first,
                                range.last,
                                basePrice,
                            ),
                            style = MaterialTheme.typography.labelSmall.copy(fontFeatureSettings = "tnum"),
                            color = MaterialTheme.colorScheme.onSurfaceVariant,
                        )
                    }

                    if (isEnabled) {
                        Row(verticalAlignment = Alignment.CenterVertically) {
                            IconButton(
                                onClick = {
                                    onUpsertRule(crop, (currentTarget - 1).coerceAtLeast(range.first), true)
                                },
                                enabled = currentTarget > range.first,
                            ) {
                                Icon(
                                    imageVector = Icons.Outlined.Remove,
                                    contentDescription = stringResource(R.string.agg_shopping_qty_dec),
                                    modifier = Modifier.size(16.dp),
                                )
                            }
                            Text(
                                text = stringResource(R.string.agg_alerts_target_fmt, currentTarget),
                                style = MaterialTheme.typography.labelMedium.copy(fontFeatureSettings = "tnum"),
                                fontWeight = FontWeight.Bold,
                                color = MaterialTheme.colorScheme.primary,
                            )
                            IconButton(
                                onClick = {
                                    onUpsertRule(crop, (currentTarget + 1).coerceAtMost(range.last), true)
                                },
                                enabled = currentTarget < range.last,
                            ) {
                                Icon(
                                    imageVector = Icons.Outlined.Add,
                                    contentDescription = stringResource(R.string.agg_shopping_qty_inc),
                                    modifier = Modifier.size(16.dp),
                                )
                            }
                        }
                    }

                    MaaSwitch(
                        checked = isEnabled,
                        onCheckedChange = { checked ->
                            if (checked) {
                                onUpsertRule(crop, currentTarget.coerceIn(range.first, range.last), true)
                            } else {
                                onRemoveRule(crop)
                            }
                        },
                    )
                }
            }
        }
    }
}
