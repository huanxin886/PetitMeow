package com.aliothmoon.maafw.ui.aggregator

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
import androidx.compose.foundation.shape.RoundedCornerShape
import androidx.compose.foundation.text.KeyboardActions
import androidx.compose.foundation.text.KeyboardOptions
import androidx.compose.material.icons.Icons
import androidx.compose.material.icons.outlined.Add
import androidx.compose.material.icons.outlined.DeleteOutline
import androidx.compose.material.icons.outlined.Remove
import androidx.compose.material.icons.outlined.Search
import androidx.compose.material.icons.outlined.ShoppingCart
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
import com.aliothmoon.maafw.aggregator.ShoppingListItem
import com.aliothmoon.maafw.theme.MaaDesignTokens
import com.aliothmoon.maafw.theme.MaaTheme
import com.aliothmoon.maafw.ui.components.MaaButton
import com.aliothmoon.maafw.ui.components.MaaCard
import com.aliothmoon.maafw.ui.components.MaaEmptyState
import com.aliothmoon.maafw.ui.components.MaaOutlinedButton
import com.aliothmoon.maafw.ui.components.MaaToneBadge

/**
 * 购物清单工具面板：增删想买商店物品、拼音联想补全、一键反查今日在售卖家（`offersToday`）并一键拜访。
 */
@OptIn(ExperimentalLayoutApi::class)
@Composable
internal fun AggregatorShoppingListTab(
    state: AggregatorShoppingListUiState,
    pagePad: Dp,
    onQueryChange: (String) -> Unit,
    onAddItem: (String) -> Unit,
    onSetQuantity: (ShoppingListItem, Int) -> Unit,
    onClearAll: () -> Unit,
    onCheckOffersToday: () -> Unit,
    onCopyStarCode: (String) -> Unit,
    onVisitStarCode: (String) -> Unit,
    onJumpToShop: () -> Unit,
) {
    val palette = MaaTheme.palette
    val items = state.state.items
    val offers = state.offersResult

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
                        horizontalArrangement = Arrangement.spacedBy(8.dp),
                        verticalAlignment = Alignment.CenterVertically,
                    ) {
                        MaaButton(
                            onClick = onCheckOffersToday,
                            enabled = !state.checkingOffers,
                            modifier = Modifier.weight(1f),
                        ) {
                            Icon(Icons.Outlined.Search, contentDescription = null, modifier = Modifier.size(16.dp))
                            Spacer(Modifier.width(6.dp))
                            Text(
                                text = if (state.checkingOffers) {
                                    stringResource(
                                        R.string.agg_shopping_checking_fmt,
                                        state.progressDone,
                                        state.progressTotal.coerceAtLeast(1),
                                    )
                                } else {
                                    stringResource(R.string.agg_shopping_check_offers)
                                },
                            )
                        }
                        TextButton(onClick = onClearAll, enabled = !state.checkingOffers) {
                            Text(text = stringResource(R.string.agg_shopping_clear_all))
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
            }
        }

        if (offers != null && offers.offersByStarCode.isNotEmpty()) {
            val rankedSellers = offers.offersByStarCode.entries
                .sortedWith(
                    compareByDescending<Map.Entry<String, Set<String>>> { it.value.size }
                        .thenBy { it.key },
                )
                .take(8)
            item(key = "shopping_top_sellers") {
                MaaCard(title = stringResource(R.string.agg_shopping_best_sellers_title)) {
                    Column(verticalArrangement = Arrangement.spacedBy(8.dp)) {
                        rankedSellers.forEachIndexed { idx, (code, matchedItems) ->
                            if (idx > 0) {
                                HorizontalDivider(color = MaterialTheme.colorScheme.outlineVariant.copy(alpha = 0.45f))
                            }
                            Column(verticalArrangement = Arrangement.spacedBy(4.dp)) {
                                Text(
                                    text = stringResource(
                                        R.string.agg_shopping_seller_hits_fmt,
                                        matchedItems.size,
                                        matchedItems.joinToString(" / "),
                                    ),
                                    style = MaterialTheme.typography.bodySmall,
                                    fontWeight = FontWeight.Medium,
                                )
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
                val matchedSellers = offers?.sellersByItemName?.get(item.itemName).orEmpty()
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
                            if (item.catalogCategory.isNotBlank() || item.catalogQuality.isNotBlank()) {
                                Row(horizontalArrangement = Arrangement.spacedBy(6.dp)) {
                                    if (item.catalogCategory.isNotBlank()) {
                                        MaaToneBadge(text = item.catalogCategory, tone = palette.neutral)
                                    }
                                    if (item.catalogQuality.isNotBlank()) {
                                        MaaToneBadge(text = item.catalogQuality, tone = palette.info)
                                    }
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
