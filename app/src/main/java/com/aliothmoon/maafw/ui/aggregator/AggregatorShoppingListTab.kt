package com.aliothmoon.maafw.ui.aggregator

import androidx.annotation.StringRes
import androidx.compose.foundation.clickable
import androidx.compose.foundation.layout.Arrangement
import androidx.compose.foundation.layout.Column
import androidx.compose.foundation.layout.ExperimentalLayoutApi
import androidx.compose.foundation.layout.FlowRow
import androidx.compose.foundation.layout.PaddingValues
import androidx.compose.foundation.layout.Row
import androidx.compose.foundation.layout.Spacer
import androidx.compose.foundation.layout.fillMaxSize
import androidx.compose.foundation.layout.fillMaxWidth
import androidx.compose.foundation.layout.height
import androidx.compose.foundation.layout.padding
import androidx.compose.foundation.layout.size
import androidx.compose.foundation.layout.width
import androidx.compose.foundation.lazy.LazyColumn
import androidx.compose.foundation.lazy.items
import androidx.compose.foundation.shape.CircleShape
import androidx.compose.foundation.shape.RoundedCornerShape
import androidx.compose.foundation.text.KeyboardActions
import androidx.compose.foundation.text.KeyboardOptions
import androidx.compose.material.icons.Icons
import androidx.compose.material.icons.automirrored.outlined.Undo
import androidx.compose.material.icons.outlined.Add
import androidx.compose.material.icons.outlined.Check
import androidx.compose.material.icons.outlined.DeleteOutline
import androidx.compose.material.icons.outlined.ExpandLess
import androidx.compose.material.icons.outlined.ExpandMore
import androidx.compose.material.icons.outlined.Refresh
import androidx.compose.material.icons.outlined.Remove
import androidx.compose.material.icons.outlined.ShoppingCart
import androidx.compose.material.icons.outlined.Shuffle
import androidx.compose.material.icons.outlined.Storefront
import androidx.compose.material3.HorizontalDivider
import androidx.compose.material3.Icon
import androidx.compose.material3.IconButton
import androidx.compose.material3.LinearProgressIndicator
import androidx.compose.material3.MaterialTheme
import androidx.compose.material3.OutlinedTextField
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
import androidx.compose.ui.text.input.ImeAction
import androidx.compose.ui.text.style.TextOverflow
import androidx.compose.ui.unit.Dp
import androidx.compose.ui.unit.dp
import com.aliothmoon.maafw.R
import com.aliothmoon.maafw.aggregator.DAILY_VISIT_PURCHASES
import com.aliothmoon.maafw.aggregator.MAX_SHOP_ITEMS
import com.aliothmoon.maafw.aggregator.ShopStop
import com.aliothmoon.maafw.aggregator.ShoppingGapReason
import com.aliothmoon.maafw.aggregator.ShoppingListItem
import com.aliothmoon.maafw.aggregator.ShoppingListStore
import com.aliothmoon.maafw.aggregator.ShoppingStopsPlanner
import com.aliothmoon.maafw.theme.MaaDesignTokens
import com.aliothmoon.maafw.theme.MaaTheme
import com.aliothmoon.maafw.ui.components.MaaButton
import com.aliothmoon.maafw.ui.components.MaaCard
import com.aliothmoon.maafw.ui.components.MaaEmptyState
import com.aliothmoon.maafw.ui.components.MaaOutlinedButton
import com.aliothmoon.maafw.ui.components.MaaToneBadge

/**
 * 购物清单与选店路线规划面板（PR #1933）：
 * 增删想买商店物品、拼音联想补全、按剩余家具/服饰额度规划最少跑店路线、换店、记为已购与原位撤销。
 */
@OptIn(ExperimentalLayoutApi::class)
@Composable
internal fun AggregatorShoppingListTab(
    state: AggregatorShoppingListUiState,
    pagePad: Dp,
    itemUsesVisitAllowance: (ShoppingListItem) -> Boolean,
    onQueryChange: (String) -> Unit,
    onAddItem: (String) -> Unit,
    onSetQuantity: (ShoppingListItem, Int) -> Unit,
    onClearAll: () -> Unit,
    onToggleRoute: () -> Unit,
    onCheckOffersToday: () -> Unit,
    onSetQuotaLeft: (Int) -> Unit,
    onBuyStop: (ShopStop) -> Unit,
    onSkipStop: (String) -> Unit,
    onRestoreSkipped: () -> Unit,
    onUndoLastStop: () -> Unit,
    onCopyStarCode: (String) -> Unit,
    onVisitStarCode: (String) -> Unit,
    onJumpToShop: () -> Unit,
) {
    val palette = MaaTheme.palette
    val items = state.state.items
    val offers = state.offersResult
    val wantsByKey = remember(items) { ShoppingStopsPlanner.shoppingWants(items) }
    val showRouteCard = wantsByKey.isNotEmpty() || state.lastReceipt != null || state.routeConflict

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
        item(key = "shopping_add_bar") {
            MaaCard {
                Row(
                    modifier = Modifier.fillMaxWidth(),
                    verticalAlignment = Alignment.CenterVertically,
                    horizontalArrangement = Arrangement.spacedBy(8.dp),
                ) {
                    OutlinedTextField(
                        value = state.addQuery,
                        onValueChange = onQueryChange,
                        placeholder = {
                            Text(
                                text = stringResource(R.string.agg_shopping_add_hint),
                                maxLines = 1,
                                overflow = TextOverflow.Ellipsis,
                            )
                        },
                        singleLine = true,
                        keyboardOptions = KeyboardOptions(imeAction = ImeAction.Done),
                        keyboardActions = KeyboardActions(
                            onDone = {
                                if (state.addQuery.isNotBlank()) onAddItem(state.addQuery)
                            },
                        ),
                        shape = RoundedCornerShape(12.dp),
                        modifier = Modifier.weight(1f),
                    )
                    MaaButton(
                        onClick = { onAddItem(state.addQuery) },
                        enabled = state.addQuery.isNotBlank(),
                    ) {
                        Text(text = stringResource(R.string.agg_shopping_add_btn))
                    }
                }

                if (state.suggestions.isNotEmpty()) {
                    FlowRow(
                        horizontalArrangement = Arrangement.spacedBy(6.dp),
                        verticalArrangement = Arrangement.spacedBy(4.dp),
                    ) {
                        state.suggestions.forEach { entry ->
                            Surface(
                                shape = RoundedCornerShape(999.dp),
                                color = MaterialTheme.colorScheme.secondaryContainer,
                                modifier = Modifier.clickable { onAddItem(entry.name) },
                            ) {
                                Text(
                                    text = "+ ${entry.name}",
                                    style = MaterialTheme.typography.labelSmall,
                                    color = MaterialTheme.colorScheme.onSecondaryContainer,
                                    modifier = Modifier.padding(horizontal = 10.dp, vertical = 5.dp),
                                )
                            }
                        }
                    }
                }

                if (items.isNotEmpty()) {
                    Row(
                        modifier = Modifier.fillMaxWidth(),
                        horizontalArrangement = Arrangement.End,
                        verticalAlignment = Alignment.CenterVertically,
                    ) {
                        TextButton(onClick = onClearAll, enabled = !state.checkingOffers) {
                            Text(text = stringResource(R.string.agg_shopping_clear_all))
                        }
                    }
                }
            }
        }

        if (showRouteCard) {
            item(key = "shopping_route_planner") {
                ShoppingRouteCard(
                    state = state,
                    wantsByKey = wantsByKey,
                    onToggleRoute = onToggleRoute,
                    onCheckOffersToday = onCheckOffersToday,
                    onSetQuotaLeft = onSetQuotaLeft,
                    onBuyStop = onBuyStop,
                    onSkipStop = onSkipStop,
                    onRestoreSkipped = onRestoreSkipped,
                    onUndoLastStop = onUndoLastStop,
                    onCopyStarCode = onCopyStarCode,
                    onVisitStarCode = onVisitStarCode,
                )
            }
        }

        if (items.isEmpty()) {
            item(key = "shopping_empty") {
                MaaCard {
                    MaaEmptyState(
                        icon = Icons.Outlined.ShoppingCart,
                        title = stringResource(R.string.agg_shopping_empty_title),
                        hint = stringResource(R.string.agg_shopping_empty_hint),
                        action = {
                            MaaOutlinedButton(onClick = onJumpToShop) {
                                Text(text = stringResource(R.string.agg_shopping_go_shop))
                            }
                        },
                    )
                }
            }
        } else {
            items(items = items, key = { it.itemName }) { item ->
                val normKey = ShoppingListStore.normalizeItemName(item.itemName)
                val allocation = if (state.routeExpanded) state.routePlan?.rows?.get(normKey) else null
                val matchedSellers = offers?.sellersByItemName?.get(item.itemName).orEmpty()
                val usesLimit = itemUsesVisitAllowance(item)
                MaaCard {
                    Row(
                        modifier = Modifier.fillMaxWidth(),
                        verticalAlignment = Alignment.CenterVertically,
                        horizontalArrangement = Arrangement.spacedBy(8.dp),
                    ) {
                        Column(modifier = Modifier.weight(1f), verticalArrangement = Arrangement.spacedBy(4.dp)) {
                            Text(
                                text = item.itemName,
                                style = MaterialTheme.typography.titleSmall,
                                fontWeight = FontWeight.SemiBold,
                            )
                            FlowRow(
                                horizontalArrangement = Arrangement.spacedBy(6.dp),
                                verticalArrangement = Arrangement.spacedBy(4.dp),
                            ) {
                                if (item.catalogCategory.isNotBlank()) {
                                    MaaToneBadge(text = item.catalogCategory, tone = palette.neutral)
                                }
                                if (item.catalogQuality.isNotBlank()) {
                                    MaaToneBadge(text = item.catalogQuality, tone = palette.info)
                                }
                                if (!usesLimit) {
                                    MaaToneBadge(
                                        text = stringResource(R.string.agg_stops_exempt_badge),
                                        tone = palette.success,
                                    )
                                }
                                allocation?.stop?.let { stopNum ->
                                    MaaToneBadge(
                                        text = stringResource(
                                            R.string.agg_stops_stop_badge_fmt,
                                            stopNum,
                                            allocation.count,
                                        ),
                                        tone = palette.info,
                                    )
                                }
                                allocation?.reason?.let { reason ->
                                    MaaToneBadge(
                                        text = stringResource(
                                            R.string.agg_stops_gap_badge_fmt,
                                            stringResource(gapReasonLabelRes(reason)),
                                            allocation.missing,
                                        ),
                                        tone = palette.warning,
                                    )
                                }
                            }
                        }
                        Row(verticalAlignment = Alignment.CenterVertically) {
                            IconButton(onClick = { onSetQuantity(item, item.quantity - 1) }) {
                                Icon(
                                    imageVector = Icons.Outlined.Remove,
                                    contentDescription = stringResource(R.string.agg_shopping_qty_dec),
                                    modifier = Modifier.size(18.dp),
                                )
                            }
                            Text(
                                text = item.quantity.toString(),
                                style = MaterialTheme.typography.bodyMedium.copy(fontFeatureSettings = "tnum"),
                                fontWeight = FontWeight.Bold,
                            )
                            IconButton(onClick = { onSetQuantity(item, item.quantity + 1) }) {
                                Icon(
                                    imageVector = Icons.Outlined.Add,
                                    contentDescription = stringResource(R.string.agg_shopping_qty_inc),
                                    modifier = Modifier.size(18.dp),
                                )
                            }
                            IconButton(onClick = { onSetQuantity(item, 0) }) {
                                Icon(
                                    imageVector = Icons.Outlined.DeleteOutline,
                                    contentDescription = stringResource(R.string.agg_shopping_remove_item),
                                    modifier = Modifier.size(18.dp),
                                )
                            }
                        }
                    }

                    if (offers != null) {
                        HorizontalDivider(color = MaterialTheme.colorScheme.outlineVariant.copy(alpha = 0.45f))
                        if (matchedSellers.isEmpty()) {
                            Text(
                                text = stringResource(R.string.agg_shopping_item_no_sellers),
                                style = MaterialTheme.typography.labelSmall,
                                color = MaterialTheme.colorScheme.onSurfaceVariant,
                            )
                        } else {
                            Text(
                                text = stringResource(R.string.agg_shopping_item_sellers_fmt, matchedSellers.size),
                                style = MaterialTheme.typography.labelSmall,
                                color = MaterialTheme.colorScheme.onSurfaceVariant,
                            )
                            Column(verticalArrangement = Arrangement.spacedBy(4.dp)) {
                                matchedSellers.take(4).forEach { code ->
                                    StarCodeActionRow(
                                        starCode = code,
                                        onCopy = { onCopyStarCode(code) },
                                        onVisit = { onVisitStarCode(code) },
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

@OptIn(ExperimentalLayoutApi::class)
@Composable
private fun ShoppingRouteCard(
    state: AggregatorShoppingListUiState,
    wantsByKey: Map<String, ShoppingListItem>,
    onToggleRoute: () -> Unit,
    onCheckOffersToday: () -> Unit,
    onSetQuotaLeft: (Int) -> Unit,
    onBuyStop: (ShopStop) -> Unit,
    onSkipStop: (String) -> Unit,
    onRestoreSkipped: () -> Unit,
    onUndoLastStop: () -> Unit,
    onCopyStarCode: (String) -> Unit,
    onVisitStarCode: (String) -> Unit,
) {
    val palette = MaaTheme.palette
    val offers = state.offersResult
    val plan = state.routePlan
    val hasOffers = offers != null

    MaaCard {
        if (wantsByKey.isNotEmpty()) {
            FlowRow(
                modifier = Modifier.fillMaxWidth(),
                horizontalArrangement = Arrangement.spacedBy(8.dp),
                verticalArrangement = Arrangement.spacedBy(8.dp),
            ) {
                MaaButton(
                    onClick = onToggleRoute,
                    enabled = !state.checkingOffers,
                ) {
                    Icon(
                        imageVector = Icons.Outlined.Storefront,
                        contentDescription = null,
                        modifier = Modifier.size(16.dp),
                    )
                    Spacer(Modifier.width(6.dp))
                    Text(
                        text = if (state.checkingOffers) {
                            stringResource(
                                R.string.agg_stops_searching_fmt,
                                state.progressDone,
                                state.progressTotal.coerceAtLeast(1),
                            )
                        } else {
                            stringResource(R.string.agg_stops_find)
                        },
                    )
                    if (hasOffers && !state.checkingOffers) {
                        Spacer(Modifier.width(4.dp))
                        Icon(
                            imageVector = if (state.routeExpanded) {
                                Icons.Outlined.ExpandLess
                            } else {
                                Icons.Outlined.ExpandMore
                            },
                            contentDescription = null,
                            modifier = Modifier.size(16.dp),
                        )
                    }
                }

                if (state.routeExpanded && state.skippedStarCodes.isNotEmpty()) {
                    MaaOutlinedButton(
                        onClick = onRestoreSkipped,
                        enabled = !state.checkingOffers,
                    ) {
                        Text(text = stringResource(R.string.agg_stops_restore))
                    }
                }

                if (state.routeExpanded && hasOffers) {
                    MaaOutlinedButton(
                        onClick = onCheckOffersToday,
                        enabled = !state.checkingOffers,
                    ) {
                        Icon(
                            imageVector = Icons.Outlined.Refresh,
                            contentDescription = null,
                            modifier = Modifier.size(15.dp),
                        )
                        Spacer(Modifier.width(4.dp))
                        Text(text = stringResource(R.string.agg_stops_again))
                    }
                }
            }

            Row(
                modifier = Modifier.fillMaxWidth(),
                verticalAlignment = Alignment.CenterVertically,
                horizontalArrangement = Arrangement.SpaceBetween,
            ) {
                Text(
                    text = stringResource(R.string.agg_stops_quota_left),
                    style = MaterialTheme.typography.bodySmall,
                    color = MaterialTheme.colorScheme.onSurfaceVariant,
                    modifier = Modifier.weight(1f),
                )
                Row(verticalAlignment = Alignment.CenterVertically) {
                    IconButton(
                        onClick = { onSetQuotaLeft(state.quotaLeft - 1) },
                        enabled = !state.checkingOffers && state.quotaLeft > 0,
                    ) {
                        Icon(
                            imageVector = Icons.Outlined.Remove,
                            contentDescription = stringResource(R.string.agg_stops_quota_dec),
                            modifier = Modifier.size(18.dp),
                        )
                    }
                    Text(
                        text = "${state.quotaLeft} / $DAILY_VISIT_PURCHASES",
                        style = MaterialTheme.typography.bodyMedium.copy(fontFeatureSettings = "tnum"),
                        fontWeight = FontWeight.Bold,
                    )
                    IconButton(
                        onClick = { onSetQuotaLeft(state.quotaLeft + 1) },
                        enabled = !state.checkingOffers && state.quotaLeft < DAILY_VISIT_PURCHASES,
                    ) {
                        Icon(
                            imageVector = Icons.Outlined.Add,
                            contentDescription = stringResource(R.string.agg_stops_quota_inc),
                            modifier = Modifier.size(18.dp),
                        )
                    }
                }
            }
        }

        if (state.checkingOffers && state.progressTotal > 0) {
            LinearProgressIndicator(
                progress = {
                    (state.progressDone.toFloat() / state.progressTotal.toFloat()).coerceIn(0f, 1f)
                },
                modifier = Modifier
                    .fillMaxWidth()
                    .height(5.dp)
                    .clip(RoundedCornerShape(3.dp)),
            )
        }

        if (state.routeConflict) {
            Surface(
                color = MaterialTheme.colorScheme.errorContainer,
                shape = RoundedCornerShape(MaaTheme.style.radii.inner),
                modifier = Modifier.fillMaxWidth(),
            ) {
                Text(
                    text = stringResource(R.string.agg_stops_conflict),
                    style = MaterialTheme.typography.bodySmall,
                    color = MaterialTheme.colorScheme.onErrorContainer,
                    modifier = Modifier.padding(horizontal = 10.dp, vertical = 8.dp),
                )
            }
        }

        state.lastReceipt?.let { receipt ->
            Surface(
                color = MaterialTheme.colorScheme.secondaryContainer.copy(alpha = 0.7f),
                shape = RoundedCornerShape(MaaTheme.style.radii.inner),
                modifier = Modifier.fillMaxWidth(),
            ) {
                Row(
                    modifier = Modifier
                        .fillMaxWidth()
                        .padding(horizontal = 10.dp, vertical = 6.dp),
                    verticalAlignment = Alignment.CenterVertically,
                    horizontalArrangement = Arrangement.spacedBy(8.dp),
                ) {
                    Text(
                        text = stringResource(
                            R.string.agg_stops_recorded_fmt,
                            receipt.pieces,
                            receipt.charged,
                        ),
                        style = MaterialTheme.typography.bodySmall,
                        color = MaterialTheme.colorScheme.onSecondaryContainer,
                        modifier = Modifier.weight(1f),
                    )
                    MaaOutlinedButton(onClick = onUndoLastStop) {
                        Icon(
                            imageVector = Icons.AutoMirrored.Outlined.Undo,
                            contentDescription = null,
                            modifier = Modifier.size(15.dp),
                        )
                        Spacer(Modifier.width(4.dp))
                        Text(text = stringResource(R.string.agg_stops_undo))
                    }
                }
            }
        }

        if (state.routeExpanded && wantsByKey.isNotEmpty() && offers != null) {
            HorizontalDivider(color = MaterialTheme.colorScheme.outlineVariant.copy(alpha = 0.45f))
            if (plan == null) {
                Text(
                    text = stringResource(R.string.agg_stops_expired),
                    style = MaterialTheme.typography.bodySmall,
                    color = MaterialTheme.colorScheme.onSurfaceVariant,
                )
            } else {
                val summaryTitle = when {
                    plan.pieces > 0 -> stringResource(
                        R.string.agg_stops_summary_fmt,
                        plan.pieces,
                        plan.stops.size,
                    )
                    state.quotaLeft <= 0 && ShoppingGapReason.OVER_LIMIT in plan.gaps ->
                        stringResource(R.string.agg_stops_used_up)
                    else -> stringResource(R.string.agg_stops_none)
                }
                Text(
                    text = summaryTitle,
                    style = MaterialTheme.typography.titleSmall,
                    fontWeight = FontWeight.SemiBold,
                )

                FlowRow(
                    horizontalArrangement = Arrangement.spacedBy(6.dp),
                    verticalArrangement = Arrangement.spacedBy(4.dp),
                ) {
                    if (plan.pieces > plan.charged) {
                        MaaToneBadge(
                            text = stringResource(R.string.agg_stops_charged_fmt, plan.charged),
                            tone = palette.info,
                        )
                    }
                    if (plan.total > plan.pieces) {
                        MaaToneBadge(
                            text = stringResource(
                                R.string.agg_stops_unplanned_fmt,
                                plan.total,
                                plan.total - plan.pieces,
                            ),
                            tone = palette.warning,
                        )
                    }
                    if (offers.checkedAtMs > 0L) {
                        MaaToneBadge(
                            text = stringResource(
                                R.string.agg_stops_checked_fmt,
                                formatClockTime(offers.checkedAtMs),
                            ),
                            tone = palette.neutral,
                        )
                    }
                }

                if (plan.stops.isNotEmpty()) {
                    Column(verticalArrangement = Arrangement.spacedBy(10.dp)) {
                        plan.stops.forEachIndexed { idx, stop ->
                            if (idx > 0) {
                                HorizontalDivider(
                                    color = MaterialTheme.colorScheme.outlineVariant.copy(alpha = 0.45f),
                                )
                            }
                            ShoppingStopRow(
                                stopNumber = idx + 1,
                                stop = stop,
                                wantsByKey = wantsByKey,
                                onBuy = { onBuyStop(stop) },
                                onSkip = { onSkipStop(stop.starCode) },
                                onCopyStarCode = { onCopyStarCode(stop.starCode) },
                                onVisitStarCode = { onVisitStarCode(stop.starCode) },
                            )
                        }
                    }
                }

                if (plan.gaps.isNotEmpty()) {
                    Column(verticalArrangement = Arrangement.spacedBy(6.dp)) {
                        plan.gaps.forEach { (reason, entries) ->
                            Surface(
                                color = MaterialTheme.colorScheme.surfaceVariant.copy(alpha = 0.55f),
                                shape = RoundedCornerShape(MaaTheme.style.radii.inner),
                                modifier = Modifier.fillMaxWidth(),
                            ) {
                                Row(
                                    modifier = Modifier
                                        .fillMaxWidth()
                                        .padding(horizontal = 10.dp, vertical = 6.dp),
                                    verticalAlignment = Alignment.CenterVertically,
                                    horizontalArrangement = Arrangement.spacedBy(8.dp),
                                ) {
                                    MaaToneBadge(
                                        text = stringResource(gapReasonLabelRes(reason)),
                                        tone = palette.warning,
                                    )
                                    val preview = entries.take(4).joinToString(" / ") { entry ->
                                        "${entry.name} ×${entry.count}"
                                    }
                                    val suffix = if (entries.size > 4) " ..." else ""
                                    Text(
                                        text = preview + suffix,
                                        style = MaterialTheme.typography.bodySmall,
                                        color = MaterialTheme.colorScheme.onSurface,
                                        modifier = Modifier.weight(1f),
                                    )
                                    if (reason == ShoppingGapReason.FAILED) {
                                        MaaOutlinedButton(
                                            onClick = onCheckOffersToday,
                                            enabled = !state.checkingOffers,
                                        ) {
                                            Text(text = stringResource(R.string.agg_stops_retry))
                                        }
                                    }
                                }
                            }
                        }
                    }
                }

                if (ShoppingGapReason.UNCHECKED in plan.gaps) {
                    Text(
                        text = stringResource(R.string.agg_stops_query_limit_fmt, MAX_SHOP_ITEMS),
                        style = MaterialTheme.typography.labelSmall,
                        color = MaterialTheme.colorScheme.onSurfaceVariant,
                    )
                }

                if (plan.pieces > 0) {
                    Text(
                        text = stringResource(R.string.agg_stops_bought_hint),
                        style = MaterialTheme.typography.labelSmall,
                        color = MaterialTheme.colorScheme.onSurfaceVariant,
                    )
                }
            }
        }
    }
}

@OptIn(ExperimentalLayoutApi::class)
@Composable
private fun ShoppingStopRow(
    stopNumber: Int,
    stop: ShopStop,
    wantsByKey: Map<String, ShoppingListItem>,
    onBuy: () -> Unit,
    onSkip: () -> Unit,
    onCopyStarCode: () -> Unit,
    onVisitStarCode: () -> Unit,
) {
    Column(verticalArrangement = Arrangement.spacedBy(6.dp)) {
        Row(
            modifier = Modifier.fillMaxWidth(),
            verticalAlignment = Alignment.CenterVertically,
            horizontalArrangement = Arrangement.spacedBy(8.dp),
        ) {
            Surface(
                shape = CircleShape,
                color = MaterialTheme.colorScheme.primaryContainer,
                modifier = Modifier.size(24.dp),
            ) {
                Row(
                    modifier = Modifier.fillMaxSize(),
                    verticalAlignment = Alignment.CenterVertically,
                    horizontalArrangement = Arrangement.Center,
                ) {
                    Text(
                        text = stopNumber.toString(),
                        style = MaterialTheme.typography.labelSmall,
                        fontWeight = FontWeight.Bold,
                        color = MaterialTheme.colorScheme.onPrimaryContainer,
                    )
                }
            }
            StarCodeActionRow(
                starCode = stop.starCode,
                onCopy = onCopyStarCode,
                onVisit = onVisitStarCode,
                modifier = Modifier.weight(1f),
            )
        }

        FlowRow(
            horizontalArrangement = Arrangement.spacedBy(6.dp),
            verticalArrangement = Arrangement.spacedBy(4.dp),
        ) {
            stop.items.forEach { line ->
                val displayName = wantsByKey[line.id]?.itemName ?: line.id
                val text = if (line.count > 1) {
                    stringResource(R.string.agg_stops_item_count_fmt, displayName, line.count)
                } else {
                    displayName
                }
                Surface(
                    shape = RoundedCornerShape(999.dp),
                    color = MaterialTheme.colorScheme.surfaceVariant.copy(alpha = 0.7f),
                ) {
                    Text(
                        text = text,
                        style = MaterialTheme.typography.labelSmall,
                        color = MaterialTheme.colorScheme.onSurfaceVariant,
                        modifier = Modifier.padding(horizontal = 8.dp, vertical = 4.dp),
                    )
                }
            }
        }

        Row(
            modifier = Modifier.fillMaxWidth(),
            horizontalArrangement = Arrangement.spacedBy(8.dp, Alignment.End),
            verticalAlignment = Alignment.CenterVertically,
        ) {
            MaaOutlinedButton(onClick = onSkip) {
                Icon(
                    imageVector = Icons.Outlined.Shuffle,
                    contentDescription = null,
                    modifier = Modifier.size(15.dp),
                )
                Spacer(Modifier.width(4.dp))
                Text(text = stringResource(R.string.agg_stops_skip))
            }
            MaaButton(onClick = onBuy) {
                Icon(
                    imageVector = Icons.Outlined.Check,
                    contentDescription = null,
                    modifier = Modifier.size(15.dp),
                )
                Spacer(Modifier.width(4.dp))
                Text(text = stringResource(R.string.agg_stops_bought))
            }
        }
    }
}

@StringRes
private fun gapReasonLabelRes(reason: ShoppingGapReason): Int = when (reason) {
    ShoppingGapReason.UNCHECKED -> R.string.agg_stops_gap_unchecked
    ShoppingGapReason.FAILED -> R.string.agg_stops_gap_failed
    ShoppingGapReason.UNSOLD -> R.string.agg_stops_gap_unsold
    ShoppingGapReason.SKIPPED -> R.string.agg_stops_gap_skipped
    ShoppingGapReason.OVER_LIMIT -> R.string.agg_stops_gap_over_limit
}
