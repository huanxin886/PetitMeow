package com.aliothmoon.maafw.ui.aggregator

import androidx.compose.foundation.background
import androidx.compose.foundation.border
import androidx.compose.foundation.clickable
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
import androidx.compose.foundation.layout.width
import androidx.compose.foundation.lazy.LazyColumn
import androidx.compose.foundation.lazy.items
import androidx.compose.foundation.rememberScrollState
import androidx.compose.foundation.shape.CircleShape
import androidx.compose.foundation.shape.RoundedCornerShape
import androidx.compose.foundation.text.KeyboardActions
import androidx.compose.foundation.text.KeyboardOptions
import androidx.compose.material.icons.Icons
import androidx.compose.material.icons.filled.Favorite
import androidx.compose.material.icons.outlined.AddShoppingCart
import androidx.compose.material.icons.outlined.Block
import androidx.compose.material.icons.outlined.Close
import androidx.compose.material.icons.outlined.ContentCopy
import androidx.compose.material.icons.outlined.FavoriteBorder
import androidx.compose.material.icons.outlined.FilterList
import androidx.compose.material.icons.outlined.NotificationsActive
import androidx.compose.material.icons.outlined.PeopleOutline
import androidx.compose.material.icons.outlined.RocketLaunch
import androidx.compose.material.icons.outlined.Search
import androidx.compose.material.icons.outlined.Storefront
import androidx.compose.material3.CircularProgressIndicator
import androidx.compose.material3.HorizontalDivider
import androidx.compose.material3.Icon
import androidx.compose.material3.IconButton
import androidx.compose.material3.MaterialTheme
import androidx.compose.material3.OutlinedTextField
import androidx.compose.material3.Surface
import androidx.compose.material3.Text
import androidx.compose.material3.TextButton
import androidx.compose.runtime.Composable
import androidx.compose.ui.Alignment
import androidx.compose.ui.Modifier
import androidx.compose.ui.draw.clip
import androidx.compose.ui.graphics.Color
import androidx.compose.ui.res.stringResource
import androidx.compose.ui.text.font.FontFamily
import androidx.compose.ui.text.font.FontWeight
import androidx.compose.ui.text.input.ImeAction
import androidx.compose.ui.text.style.TextOverflow
import androidx.compose.ui.unit.Dp
import androidx.compose.ui.unit.dp
import com.aliothmoon.maafw.R
import com.aliothmoon.maafw.aggregator.AggregatorChannel
import com.aliothmoon.maafw.aggregator.AggregatorDataCatalog
import com.aliothmoon.maafw.aggregator.AggregatorFormatting
import com.aliothmoon.maafw.aggregator.AggregatorListingItem
import com.aliothmoon.maafw.aggregator.AggregatorShopFacets
import com.aliothmoon.maafw.aggregator.AggregatorShopFilters
import com.aliothmoon.maafw.aggregator.CropPriceEntry
import com.aliothmoon.maafw.aggregator.ShopCollectionBadgeState
import com.aliothmoon.maafw.aggregator.ShopFilterGroup
import com.aliothmoon.maafw.theme.MaaDesignTokens
import com.aliothmoon.maafw.theme.MaaTheme
import com.aliothmoon.maafw.ui.components.MaaCard
import com.aliothmoon.maafw.ui.components.MaaChoiceChip
import com.aliothmoon.maafw.ui.components.MaaEmptyState
import com.aliothmoon.maafw.ui.components.MaaOutlinedButton
import com.aliothmoon.maafw.ui.components.MaaToneBadge
import java.util.Locale
import kotlin.math.roundToInt

/**
 * 5 大频道统一列表内容分发器（格连商店 / 今日菜价 / 特色花卉 / 寄卖 / 求购）。
 */
@Composable
internal fun AggregatorChannelContent(
    state: AggregatorUiState,
    pagePad: Dp,
    shopItemCollectionState: (String) -> ShopCollectionBadgeState,
    onSearchChange: (String) -> Unit,
    onSubmitSearch: () -> Unit,
    onToggleShopTag: (ShopFilterGroup, String) -> Unit,
    onClearShopGroup: (ShopFilterGroup) -> Unit,
    onToggleShopDrawer: () -> Unit,
    onToggleShopUncollected: () -> Unit,
    onSelectCropFilter: (String) -> Unit,
    onSelectVegetableSort: (VegetableSortMode) -> Unit,
    onSelectFlowerFilter: (String) -> Unit,
    onToggleTradeOpenOnly: () -> Unit,
    onResetFilters: () -> Unit,
    onRefresh: () -> Unit,
    onLoadMore: () -> Unit,
    onCopyStarCode: (String) -> Unit,
    onCopyUid: (String) -> Unit,
    onVisitStarCode: (String) -> Unit,
    onLikeItem: (AggregatorListingItem) -> Unit,
    onOpenShopSellers: (AggregatorListingItem) -> Unit,
    onAddToShoppingList: (AggregatorListingItem) -> Unit,
    onQuickAddPriceAlert: (crop: String, targetPrice: Int) -> Unit,
    onRequestSoldOut: (AggregatorListingItem) -> Unit,
) {
    if (!state.source.supportsChannel(state.activeChannel)) {
        Box(
            modifier = Modifier
                .fillMaxSize()
                .padding(pagePad),
            contentAlignment = Alignment.Center,
        ) {
            MaaCard {
                MaaEmptyState(
                    icon = Icons.Outlined.Storefront,
                    title = stringResource(channelLabelRes(state.activeChannel)),
                    hint = stringResource(R.string.agg_channel_unsupported_hint),
                )
            }
        }
        return
    }

    LazyColumn(
        modifier = Modifier.fillMaxSize(),
        contentPadding = PaddingValues(
            start = pagePad,
            end = pagePad,
            top = MaaDesignTokens.Spacing.xs,
            bottom = 88.dp,
        ),
        verticalArrangement = Arrangement.spacedBy(MaaDesignTokens.Spacing.sm),
    ) {
        item(key = "channel_filter_bar_${state.activeChannel.wireId}") {
            ChannelFilterHeader(
                state = state,
                onSearchChange = onSearchChange,
                onSubmitSearch = onSubmitSearch,
                onToggleShopTag = onToggleShopTag,
                onClearShopGroup = onClearShopGroup,
                onToggleShopDrawer = onToggleShopDrawer,
                onToggleShopUncollected = onToggleShopUncollected,
                onSelectCropFilter = onSelectCropFilter,
                onSelectVegetableSort = onSelectVegetableSort,
                onSelectFlowerFilter = onSelectFlowerFilter,
                onToggleTradeOpenOnly = onToggleTradeOpenOnly,
                onResetFilters = onResetFilters,
            )
        }

        if (state.loading && state.displayItems.isEmpty()) {
            item(key = "channel_loading") {
                Box(
                    modifier = Modifier
                        .fillMaxWidth()
                        .padding(vertical = 48.dp),
                    contentAlignment = Alignment.Center,
                ) {
                    Column(
                        horizontalAlignment = Alignment.CenterHorizontally,
                        verticalArrangement = Arrangement.spacedBy(10.dp),
                    ) {
                        CircularProgressIndicator()
                        Text(
                            text = stringResource(R.string.agg_loading),
                            style = MaterialTheme.typography.bodySmall,
                            color = MaterialTheme.colorScheme.onSurfaceVariant,
                        )
                    }
                }
            }
        } else if (state.displayItems.isEmpty()) {
            item(key = "channel_empty") {
                MaaCard {
                    MaaEmptyState(
                        icon = Icons.Outlined.Storefront,
                        title = stringResource(R.string.agg_empty_title),
                        hint = stringResource(R.string.agg_empty_hint),
                        action = {
                            MaaOutlinedButton(onClick = onRefresh) {
                                Text(text = stringResource(R.string.agg_action_refresh))
                            }
                        },
                    )
                }
            }
        } else {
            items(
                items = state.displayItems,
                key = { "${it.channel.wireId}:${it.id}:${it.itemName}:${it.starCode}" },
            ) { item ->
                when (state.activeChannel) {
                    AggregatorChannel.SHOP -> ShopListingCard(
                        item = item,
                        writable = state.source.isWritable,
                        collectionState = shopItemCollectionState(item.itemName.ifBlank { item.title }),
                        liked = item.likeKey in state.likedKeys,
                        busy = "like:${item.channel.wireId}:${item.id}" in state.busyActionKeys,
                        onCopyStarCode = onCopyStarCode,
                        onVisitStarCode = onVisitStarCode,
                        onViewAllSellers = { onOpenShopSellers(item) },
                        onAddToShoppingList = { onAddToShoppingList(item) },
                        onLike = { onLikeItem(item) },
                    )

                    AggregatorChannel.VEGETABLE_PRICE -> VegetablePriceCard(
                        item = item,
                        writable = state.source.isWritable,
                        liked = item.likeKey in state.likedKeys,
                        busy = "like:${item.channel.wireId}:${item.id}" in state.busyActionKeys,
                        onCopyStarCode = onCopyStarCode,
                        onCopyUid = onCopyUid,
                        onVisitStarCode = onVisitStarCode,
                        onLike = { onLikeItem(item) },
                        onAddAlert = onQuickAddPriceAlert,
                    )

                    AggregatorChannel.FEATURED_FLOWER -> FeaturedFlowerCard(
                        item = item,
                        onCopyStarCode = onCopyStarCode,
                        onVisitStarCode = onVisitStarCode,
                    )

                    AggregatorChannel.CONSIGNMENT, AggregatorChannel.WANTED -> TradeListingCard(
                        item = item,
                        writable = state.source.isWritable,
                        liked = item.likeKey in state.likedKeys,
                        likeBusy = "like:${item.channel.wireId}:${item.id}" in state.busyActionKeys,
                        soldOutBusy = "sold_out:${item.id}" in state.busyActionKeys,
                        onCopyStarCode = onCopyStarCode,
                        onCopyUid = onCopyUid,
                        onVisitStarCode = onVisitStarCode,
                        onLike = { onLikeItem(item) },
                        onMarkSoldOut = { onRequestSoldOut(item) },
                    )
                }
            }

            if (state.hasMore) {
                item(key = "channel_load_more") {
                    Box(
                        modifier = Modifier
                            .fillMaxWidth()
                            .padding(vertical = 6.dp),
                        contentAlignment = Alignment.Center,
                    ) {
                        MaaOutlinedButton(
                            onClick = onLoadMore,
                            enabled = !state.loadingMore,
                        ) {
                            if (state.loadingMore) {
                                CircularProgressIndicator(
                                    modifier = Modifier.size(16.dp),
                                    strokeWidth = 2.dp,
                                )
                                Spacer(Modifier.width(8.dp))
                                Text(text = stringResource(R.string.agg_loading_more))
                            } else {
                                Text(text = stringResource(R.string.agg_load_more))
                            }
                        }
                    }
                }
            }
        }
    }
}

@Composable
private fun ChannelFilterHeader(
    state: AggregatorUiState,
    onSearchChange: (String) -> Unit,
    onSubmitSearch: () -> Unit,
    onToggleShopTag: (ShopFilterGroup, String) -> Unit,
    onClearShopGroup: (ShopFilterGroup) -> Unit,
    onToggleShopDrawer: () -> Unit,
    onToggleShopUncollected: () -> Unit,
    onSelectCropFilter: (String) -> Unit,
    onSelectVegetableSort: (VegetableSortMode) -> Unit,
    onSelectFlowerFilter: (String) -> Unit,
    onToggleTradeOpenOnly: () -> Unit,
    onResetFilters: () -> Unit,
) {
    Column(verticalArrangement = Arrangement.spacedBy(MaaDesignTokens.Spacing.xs)) {
        OutlinedTextField(
            value = state.searchQuery,
            onValueChange = onSearchChange,
            placeholder = {
                Text(
                    text = stringResource(R.string.agg_search_hint),
                    maxLines = 1,
                    overflow = TextOverflow.Ellipsis,
                )
            },
            leadingIcon = {
                Icon(Icons.Outlined.Search, contentDescription = null, modifier = Modifier.size(18.dp))
            },
            trailingIcon = if (state.searchQuery.isNotEmpty()) {
                {
                    IconButton(onClick = { onSearchChange("") }) {
                        Icon(
                            imageVector = Icons.Outlined.Close,
                            contentDescription = stringResource(R.string.agg_search_clear),
                            modifier = Modifier.size(18.dp),
                        )
                    }
                }
            } else {
                null
            },
            singleLine = true,
            keyboardOptions = KeyboardOptions(imeAction = ImeAction.Search),
            keyboardActions = KeyboardActions(onSearch = { onSubmitSearch() }),
            shape = RoundedCornerShape(12.dp),
            modifier = Modifier.fillMaxWidth(),
        )

        when (state.activeChannel) {
            AggregatorChannel.SHOP -> ShopFilterBar(
                filters = state.shopFilters,
                facets = state.shopFacets,
                expanded = state.shopFilterDrawerExpanded,
                uncollectedOnly = state.shopUncollectedOnly,
                matchedCount = state.displayItems.size,
                totalCount = state.rawItems.size,
                onToggleTag = onToggleShopTag,
                onClearGroup = onClearShopGroup,
                onToggleExpanded = onToggleShopDrawer,
                onToggleUncollected = onToggleShopUncollected,
                onResetAll = onResetFilters,
            )

            AggregatorChannel.VEGETABLE_PRICE -> {
                Row(
                    modifier = Modifier
                        .fillMaxWidth()
                        .horizontalScroll(rememberScrollState()),
                    horizontalArrangement = Arrangement.spacedBy(6.dp),
                ) {
                    MaaChoiceChip(
                        label = stringResource(R.string.agg_veg_sort_price_desc),
                        selected = state.vegetableSort == VegetableSortMode.PRICE_DESC,
                        onClick = { onSelectVegetableSort(VegetableSortMode.PRICE_DESC) },
                    )
                    MaaChoiceChip(
                        label = stringResource(R.string.agg_veg_sort_price_asc),
                        selected = state.vegetableSort == VegetableSortMode.PRICE_ASC,
                        onClick = { onSelectVegetableSort(VegetableSortMode.PRICE_ASC) },
                    )
                    MaaChoiceChip(
                        label = stringResource(R.string.agg_veg_sort_latest),
                        selected = state.vegetableSort == VegetableSortMode.LATEST,
                        onClick = { onSelectVegetableSort(VegetableSortMode.LATEST) },
                    )
                }
                Row(
                    modifier = Modifier
                        .fillMaxWidth()
                        .horizontalScroll(rememberScrollState()),
                    horizontalArrangement = Arrangement.spacedBy(6.dp),
                ) {
                    MaaChoiceChip(
                        label = stringResource(R.string.agg_filter_all),
                        selected = state.selectedCropFilter.isEmpty(),
                        onClick = { onSelectCropFilter("") },
                    )
                    AggregatorDataCatalog.DEFAULT_VEGETABLE_CROPS.forEach { crop ->
                        MaaChoiceChip(
                            label = crop,
                            selected = state.selectedCropFilter == crop,
                            onClick = { onSelectCropFilter(crop) },
                        )
                    }
                }
            }

            AggregatorChannel.FEATURED_FLOWER -> {
                Row(
                    modifier = Modifier
                        .fillMaxWidth()
                        .horizontalScroll(rememberScrollState()),
                    horizontalArrangement = Arrangement.spacedBy(6.dp),
                ) {
                    MaaChoiceChip(
                        label = stringResource(R.string.agg_filter_all),
                        selected = state.selectedFlowerFilter.isEmpty(),
                        onClick = { onSelectFlowerFilter("") },
                    )
                    AggregatorDataCatalog.FEATURED_FLOWER_TYPES.forEach { flower ->
                        MaaChoiceChip(
                            label = flower,
                            selected = state.selectedFlowerFilter == flower,
                            onClick = { onSelectFlowerFilter(flower) },
                        )
                    }
                }
            }

            AggregatorChannel.CONSIGNMENT, AggregatorChannel.WANTED -> {
                Row(
                    modifier = Modifier.fillMaxWidth(),
                    horizontalArrangement = Arrangement.spacedBy(6.dp),
                    verticalAlignment = Alignment.CenterVertically,
                ) {
                    MaaChoiceChip(
                        label = stringResource(R.string.agg_trade_open_only),
                        selected = state.tradeOpenOnly,
                        onClick = onToggleTradeOpenOnly,
                    )
                    if (state.searchQuery.isNotBlank() || state.tradeOpenOnly) {
                        TextButton(onClick = onResetFilters) {
                            Text(text = stringResource(R.string.agg_filter_clear))
                        }
                    }
                }
            }
        }
    }
}

@OptIn(ExperimentalLayoutApi::class)
@Composable
private fun ShopFilterBar(
    filters: AggregatorShopFilters,
    facets: AggregatorShopFacets,
    expanded: Boolean,
    uncollectedOnly: Boolean,
    matchedCount: Int,
    totalCount: Int,
    onToggleTag: (ShopFilterGroup, String) -> Unit,
    onClearGroup: (ShopFilterGroup) -> Unit,
    onToggleExpanded: () -> Unit,
    onToggleUncollected: () -> Unit,
    onResetAll: () -> Unit,
) {
    val categories = facets.categories.ifEmpty { AggregatorDataCatalog.CORE_SHOP_CATEGORIES }
    Column(verticalArrangement = Arrangement.spacedBy(6.dp)) {
        Row(
            modifier = Modifier
                .fillMaxWidth()
                .horizontalScroll(rememberScrollState()),
            horizontalArrangement = Arrangement.spacedBy(6.dp),
            verticalAlignment = Alignment.CenterVertically,
        ) {
            MaaChoiceChip(
                label = stringResource(R.string.agg_filter_all),
                selected = filters.categories.isEmpty(),
                onClick = { onClearGroup(ShopFilterGroup.CATEGORIES) },
            )
            categories.forEach { cat ->
                MaaChoiceChip(
                    label = cat,
                    selected = cat in filters.categories,
                    onClick = { onToggleTag(ShopFilterGroup.CATEGORIES, cat) },
                )
            }
        }

        Row(
            modifier = Modifier.fillMaxWidth(),
            horizontalArrangement = Arrangement.spacedBy(6.dp),
            verticalAlignment = Alignment.CenterVertically,
        ) {
            MaaChoiceChip(
                label = stringResource(R.string.agg_shop_uncollected_only),
                selected = uncollectedOnly,
                onClick = onToggleUncollected,
            )
            MaaChoiceChip(
                label = if (filters.activeCount > 0) {
                    stringResource(R.string.agg_shop_more_filters_fmt, filters.activeCount)
                } else {
                    stringResource(R.string.agg_shop_more_filters)
                },
                selected = expanded || filters.activeCount > 0,
                leading = {
                    Icon(
                        imageVector = Icons.Outlined.FilterList,
                        contentDescription = null,
                        modifier = Modifier.size(14.dp),
                    )
                },
                onClick = onToggleExpanded,
            )
            Spacer(Modifier.weight(1f))
            if (totalCount > 0) {
                Text(
                    text = stringResource(R.string.agg_shop_match_count_fmt, matchedCount, totalCount),
                    style = MaterialTheme.typography.labelSmall.copy(fontFeatureSettings = "tnum"),
                    color = MaterialTheme.colorScheme.onSurfaceVariant,
                )
            }
            if (!filters.isEmpty || uncollectedOnly) {
                TextButton(onClick = onResetAll) {
                    Text(text = stringResource(R.string.agg_filter_clear))
                }
            }
        }

        if (expanded) {
            MaaCard {
                Column(verticalArrangement = Arrangement.spacedBy(8.dp)) {
                    if (facets.showSubcategories && facets.subcategories.isNotEmpty()) {
                        ShopFacetRow(
                            title = stringResource(R.string.agg_shop_group_subcategories),
                            options = facets.subcategories,
                            selected = filters.subcategories,
                            isColor = false,
                            onToggle = { onToggleTag(ShopFilterGroup.SUBCATEGORIES, it) },
                            onClear = { onClearGroup(ShopFilterGroup.SUBCATEGORIES) },
                        )
                    }
                    if (facets.showItemTypes && facets.itemTypes.isNotEmpty()) {
                        ShopFacetRow(
                            title = stringResource(R.string.agg_shop_group_item_types),
                            options = facets.itemTypes,
                            selected = filters.itemTypes,
                            isColor = false,
                            onToggle = { onToggleTag(ShopFilterGroup.ITEM_TYPES, it) },
                            onClear = { onClearGroup(ShopFilterGroup.ITEM_TYPES) },
                        )
                    }
                    if (facets.colors.isNotEmpty()) {
                        ShopFacetRow(
                            title = stringResource(R.string.agg_shop_group_colors),
                            options = facets.colors,
                            selected = filters.colors,
                            isColor = true,
                            onToggle = { onToggleTag(ShopFilterGroup.COLORS, it) },
                            onClear = { onClearGroup(ShopFilterGroup.COLORS) },
                        )
                    }
                    if (facets.materials.isNotEmpty()) {
                        ShopFacetRow(
                            title = stringResource(R.string.agg_shop_group_materials),
                            options = facets.materials,
                            selected = filters.materials,
                            isColor = false,
                            onToggle = { onToggleTag(ShopFilterGroup.MATERIALS, it) },
                            onClear = { onClearGroup(ShopFilterGroup.MATERIALS) },
                        )
                    }
                    if (facets.styles.isNotEmpty()) {
                        ShopFacetRow(
                            title = stringResource(R.string.agg_shop_group_styles),
                            options = facets.styles,
                            selected = filters.styles,
                            isColor = false,
                            onToggle = { onToggleTag(ShopFilterGroup.STYLES, it) },
                            onClear = { onClearGroup(ShopFilterGroup.STYLES) },
                        )
                    }
                    if (facets.qualities.isNotEmpty()) {
                        ShopFacetRow(
                            title = stringResource(R.string.agg_shop_group_qualities),
                            options = facets.qualities,
                            selected = filters.qualities,
                            isColor = false,
                            onToggle = { onToggleTag(ShopFilterGroup.QUALITIES, it) },
                            onClear = { onClearGroup(ShopFilterGroup.QUALITIES) },
                        )
                    }
                }
            }
        }
    }
}

@Composable
private fun ShopFacetRow(
    title: String,
    options: List<String>,
    selected: Set<String>,
    isColor: Boolean,
    onToggle: (String) -> Unit,
    onClear: () -> Unit,
) {
    Column(verticalArrangement = Arrangement.spacedBy(4.dp)) {
        Text(
            text = title,
            style = MaterialTheme.typography.labelMedium,
            color = MaterialTheme.colorScheme.onSurfaceVariant,
        )
        Row(
            modifier = Modifier
                .fillMaxWidth()
                .horizontalScroll(rememberScrollState()),
            horizontalArrangement = Arrangement.spacedBy(6.dp),
        ) {
            MaaChoiceChip(
                label = stringResource(R.string.agg_filter_all),
                selected = selected.isEmpty(),
                onClick = onClear,
            )
            options.forEach { tag ->
                val swatchColor = if (isColor) parseSwatchColor(AggregatorDataCatalog.SHOP_COLOR_SWATCH_HEX[tag]) else null
                MaaChoiceChip(
                    label = tag,
                    selected = tag in selected,
                    leading = swatchColor?.let { color ->
                        {
                            Box(
                                modifier = Modifier
                                    .size(10.dp)
                                    .clip(CircleShape)
                                    .background(color)
                                    .border(0.5.dp, MaterialTheme.colorScheme.outline, CircleShape),
                            )
                        }
                    },
                    onClick = { onToggle(tag) },
                )
            }
        }
    }
}

@OptIn(ExperimentalLayoutApi::class)
@Composable
private fun ShopListingCard(
    item: AggregatorListingItem,
    writable: Boolean,
    collectionState: ShopCollectionBadgeState,
    liked: Boolean,
    busy: Boolean,
    onCopyStarCode: (String) -> Unit,
    onVisitStarCode: (String) -> Unit,
    onViewAllSellers: () -> Unit,
    onAddToShoppingList: () -> Unit,
    onLike: () -> Unit,
) {
    val palette = MaaTheme.palette
    val name = item.itemName.ifBlank { item.title }.ifBlank { stringResource(R.string.agg_unnamed) }
    val price = item.displayPrice
    val previewCodes = buildList {
        if (item.starCode.isNotBlank()) add(item.starCode)
        item.sellerPreviews.forEach { seller ->
            if (seller.starCode.isNotBlank() && seller.starCode !in this) {
                add(seller.starCode)
            }
        }
    }

    MaaCard(
        title = name,
        trailing = {
            Row(
                verticalAlignment = Alignment.CenterVertically,
                horizontalArrangement = Arrangement.spacedBy(6.dp),
            ) {
                if (price != null) {
                    Text(
                        text = stringResource(R.string.agg_price_fmt, formatPriceNumber(price)),
                        style = MaterialTheme.typography.labelLarge.copy(fontFeatureSettings = "tnum"),
                        fontWeight = FontWeight.Bold,
                        color = MaterialTheme.colorScheme.primary,
                    )
                }
                when (collectionState) {
                    ShopCollectionBadgeState.COLLECTED -> MaaToneBadge(
                        text = stringResource(R.string.agg_shop_badge_collected),
                        tone = palette.success,
                    )

                    ShopCollectionBadgeState.UNCOLLECTED -> MaaToneBadge(
                        text = stringResource(R.string.agg_shop_badge_uncollected),
                        tone = palette.warning,
                    )

                    ShopCollectionBadgeState.NOT_TRACKABLE -> Unit
                }
            }
        },
    ) {
        val tags = buildList {
            if (item.catalogCategory.isNotBlank()) add(item.catalogCategory)
            if (item.catalogSubcategory.isNotBlank()) add(item.catalogSubcategory)
            if (item.catalogQuality.isNotBlank()) add(item.catalogQuality)
            addAll(item.catalogStyles.take(2))
            addAll(item.catalogColors.take(2))
        }
        if (tags.isNotEmpty()) {
            FlowRow(
                horizontalArrangement = Arrangement.spacedBy(6.dp),
                verticalArrangement = Arrangement.spacedBy(4.dp),
            ) {
                tags.forEach { tag ->
                    MaaToneBadge(text = tag, tone = palette.neutral)
                }
            }
        }

        if (previewCodes.isNotEmpty()) {
            Column(verticalArrangement = Arrangement.spacedBy(4.dp)) {
                previewCodes.take(3).forEach { code ->
                    StarCodeActionRow(
                        starCode = code,
                        onCopy = { onCopyStarCode(code) },
                        onVisit = { onVisitStarCode(code) },
                    )
                }
            }
        }

        Row(
            modifier = Modifier.fillMaxWidth(),
            verticalAlignment = Alignment.CenterVertically,
            horizontalArrangement = Arrangement.spacedBy(8.dp),
        ) {
            if (item.effectiveSellerCount > 0) {
                TextButton(onClick = onViewAllSellers) {
                    Icon(Icons.Outlined.PeopleOutline, contentDescription = null, modifier = Modifier.size(16.dp))
                    Spacer(Modifier.width(4.dp))
                    Text(
                        text = if (item.effectiveSellerCount > previewCodes.size) {
                            stringResource(R.string.agg_shop_sellers_count_fmt, item.effectiveSellerCount)
                        } else {
                            stringResource(R.string.agg_shop_view_sellers)
                        },
                    )
                }
            }
            Spacer(Modifier.weight(1f))
            MaaOutlinedButton(
                onClick = onAddToShoppingList,
                contentPadding = PaddingValues(horizontal = 10.dp, vertical = 6.dp),
            ) {
                Icon(Icons.Outlined.AddShoppingCart, contentDescription = null, modifier = Modifier.size(15.dp))
                Spacer(Modifier.width(4.dp))
                Text(text = stringResource(R.string.agg_shop_add_to_list))
            }
            if (writable && item.id.isNotBlank() && item.starCode.isNotBlank()) {
                LikeButton(
                    likes = item.likes,
                    liked = liked,
                    enabled = !busy,
                    onClick = onLike,
                )
            }
        }
    }
}

@Composable
private fun VegetablePriceCard(
    item: AggregatorListingItem,
    writable: Boolean,
    liked: Boolean,
    busy: Boolean,
    onCopyStarCode: (String) -> Unit,
    onCopyUid: (String) -> Unit,
    onVisitStarCode: (String) -> Unit,
    onLike: () -> Unit,
    onAddAlert: (crop: String, targetPrice: Int) -> Unit,
) {
    val quotes = item.cropPrices

    MaaCard {
        if (quotes.isNotEmpty()) {
            Column(verticalArrangement = Arrangement.spacedBy(6.dp)) {
                quotes.forEachIndexed { idx, entry ->
                    if (idx > 0) {
                        HorizontalDivider(color = MaterialTheme.colorScheme.outlineVariant.copy(alpha = 0.45f))
                    }
                    CropQuoteRow(
                        entry = entry,
                        onAddAlert = { onAddAlert(entry.crop, entry.priceInt) },
                    )
                }
            }
        } else if (item.title.isNotBlank()) {
            Text(
                text = item.title,
                style = MaterialTheme.typography.titleSmall,
                fontWeight = FontWeight.SemiBold,
            )
        }

        if (item.notes.isNotBlank()) {
            Text(
                text = item.notes,
                style = MaterialTheme.typography.bodySmall,
                color = MaterialTheme.colorScheme.onSurfaceVariant,
                maxLines = 2,
                overflow = TextOverflow.Ellipsis,
            )
        }

        ListingAuthorFooter(
            item = item,
            onCopyStarCode = onCopyStarCode,
            onCopyUid = onCopyUid,
            onVisitStarCode = onVisitStarCode,
            trailingAction = if (writable && item.channel.supportsLike) {
                {
                    LikeButton(
                        likes = item.likes,
                        liked = liked,
                        enabled = !busy,
                        onClick = onLike,
                    )
                }
            } else {
                null
            },
        )
    }
}

@Composable
private fun CropQuoteRow(
    entry: CropPriceEntry,
    onAddAlert: () -> Unit,
) {
    val palette = MaaTheme.palette
    val multText = String.format(Locale.US, "%.2f", entry.premiumMultiplier)
    val pct = entry.pct
    val tone = when {
        entry.premiumMultiplier >= 1.5 -> palette.success
        entry.premiumMultiplier >= 1.1 -> palette.info
        else -> palette.neutral
    }

    Row(
        modifier = Modifier.fillMaxWidth(),
        verticalAlignment = Alignment.CenterVertically,
        horizontalArrangement = Arrangement.spacedBy(8.dp),
    ) {
        Text(
            text = entry.crop,
            style = MaterialTheme.typography.titleSmall,
            fontWeight = FontWeight.SemiBold,
            modifier = Modifier.weight(1f),
            maxLines = 1,
            overflow = TextOverflow.Ellipsis,
        )
        Text(
            text = stringResource(R.string.agg_price_fmt, entry.priceInt.toString()),
            style = MaterialTheme.typography.titleSmall.copy(fontFeatureSettings = "tnum"),
            fontWeight = FontWeight.Bold,
            color = MaterialTheme.colorScheme.primary,
        )
        MaaToneBadge(
            text = stringResource(R.string.agg_veg_multiplier_fmt, multText),
            tone = tone,
        )
        if (pct != null) {
            val pctSign = if (pct > 0.0) "+" else ""
            Text(
                text = "$pctSign${pct.roundToInt()}%",
                style = MaterialTheme.typography.labelSmall.copy(fontFeatureSettings = "tnum"),
                color = if (pct >= 0.0) palette.success.content else MaterialTheme.colorScheme.error,
            )
        }
        TextButton(
            onClick = onAddAlert,
            contentPadding = PaddingValues(horizontal = 6.dp, vertical = 2.dp),
        ) {
            Icon(Icons.Outlined.NotificationsActive, contentDescription = null, modifier = Modifier.size(14.dp))
            Spacer(Modifier.width(2.dp))
            Text(text = stringResource(R.string.agg_veg_add_alert), style = MaterialTheme.typography.labelSmall)
        }
    }
}

@Composable
private fun FeaturedFlowerCard(
    item: AggregatorListingItem,
    onCopyStarCode: (String) -> Unit,
    onVisitStarCode: (String) -> Unit,
) {
    val flowerName = item.flower.ifBlank { item.itemName.ifBlank { item.title } }
        .ifBlank { stringResource(R.string.agg_unnamed) }

    MaaCard(
        title = flowerName,
        trailing = if (item.createdAt.isNotBlank()) {
            {
                Text(
                    text = item.createdAt.take(16),
                    style = MaterialTheme.typography.labelSmall.copy(fontFeatureSettings = "tnum"),
                    color = MaterialTheme.colorScheme.onSurfaceVariant,
                )
            }
        } else {
            null
        },
    ) {
        if (item.starCode.isNotBlank()) {
            StarCodeActionRow(
                starCode = item.starCode,
                onCopy = { onCopyStarCode(item.starCode) },
                onVisit = { onVisitStarCode(item.starCode) },
            )
        } else {
            Text(
                text = stringResource(R.string.agg_no_star_code),
                style = MaterialTheme.typography.bodySmall,
                color = MaterialTheme.colorScheme.onSurfaceVariant,
            )
        }
    }
}

@Composable
private fun TradeListingCard(
    item: AggregatorListingItem,
    writable: Boolean,
    liked: Boolean,
    likeBusy: Boolean,
    soldOutBusy: Boolean,
    onCopyStarCode: (String) -> Unit,
    onCopyUid: (String) -> Unit,
    onVisitStarCode: (String) -> Unit,
    onLike: () -> Unit,
    onMarkSoldOut: () -> Unit,
) {
    val palette = MaaTheme.palette
    val name = item.itemName.ifBlank { item.title }.ifBlank { stringResource(R.string.agg_unnamed) }
    val price = item.displayPrice

    MaaCard(
        title = name,
        trailing = {
            Row(
                verticalAlignment = Alignment.CenterVertically,
                horizontalArrangement = Arrangement.spacedBy(6.dp),
            ) {
                MaaToneBadge(
                    text = stringResource(R.string.agg_qty_fmt, item.itemCount.coerceAtLeast(1)),
                    tone = palette.info,
                )
                MaaToneBadge(
                    text = stringResource(
                        if (item.isStillOpen) R.string.agg_status_open else R.string.agg_status_completed,
                    ),
                    tone = if (item.isStillOpen) palette.success else palette.neutral,
                )
            }
        },
    ) {
        Row(
            modifier = Modifier.fillMaxWidth(),
            horizontalArrangement = Arrangement.spacedBy(8.dp),
            verticalAlignment = Alignment.CenterVertically,
        ) {
            if (price != null) {
                Text(
                    text = stringResource(R.string.agg_price_fmt, formatPriceNumber(price)),
                    style = MaterialTheme.typography.labelLarge.copy(fontFeatureSettings = "tnum"),
                    fontWeight = FontWeight.Bold,
                    color = MaterialTheme.colorScheme.primary,
                )
            }
            if (item.channel == AggregatorChannel.WANTED && item.offerCount > 0) {
                MaaToneBadge(
                    text = stringResource(R.string.agg_wanted_offers_fmt, item.offerCount),
                    tone = palette.violet,
                )
            }
        }

        if (item.notes.isNotBlank()) {
            Text(
                text = item.notes,
                style = MaterialTheme.typography.bodySmall,
                color = MaterialTheme.colorScheme.onSurfaceVariant,
                maxLines = 3,
                overflow = TextOverflow.Ellipsis,
            )
        }

        ListingAuthorFooter(
            item = item,
            onCopyStarCode = onCopyStarCode,
            onCopyUid = onCopyUid,
            onVisitStarCode = onVisitStarCode,
            trailingAction = if (writable) {
                {
                    Row(
                        verticalAlignment = Alignment.CenterVertically,
                        horizontalArrangement = Arrangement.spacedBy(4.dp),
                    ) {
                        if (item.channel == AggregatorChannel.CONSIGNMENT && item.isStillOpen) {
                            IconButton(
                                onClick = onMarkSoldOut,
                                enabled = !soldOutBusy,
                            ) {
                                Icon(
                                    imageVector = Icons.Outlined.Block,
                                    contentDescription = stringResource(R.string.agg_consignment_mark_sold_out),
                                    modifier = Modifier.size(18.dp),
                                )
                            }
                        }
                        if (item.channel.supportsLike) {
                            LikeButton(
                                likes = item.likes,
                                liked = liked,
                                enabled = !likeBusy,
                                onClick = onLike,
                            )
                        }
                    }
                }
            } else {
                null
            },
        )
    }
}

@Composable
internal fun ListingAuthorFooter(
    item: AggregatorListingItem,
    onCopyStarCode: (String) -> Unit,
    onCopyUid: (String) -> Unit,
    onVisitStarCode: (String) -> Unit,
    trailingAction: (@Composable () -> Unit)? = null,
) {
    Column(verticalArrangement = Arrangement.spacedBy(6.dp)) {
        Row(
            modifier = Modifier.fillMaxWidth(),
            verticalAlignment = Alignment.CenterVertically,
            horizontalArrangement = Arrangement.spacedBy(8.dp),
        ) {
            Text(
                text = item.authorName.ifBlank { stringResource(R.string.agg_anonymous) },
                style = MaterialTheme.typography.bodySmall,
                color = MaterialTheme.colorScheme.onSurfaceVariant,
                maxLines = 1,
                overflow = TextOverflow.Ellipsis,
                modifier = Modifier.weight(1f),
            )
            if (item.authorUid.isNotBlank()) {
                Text(
                    text = "UID ${AggregatorFormatting.maskUid(item.authorUid)}",
                    style = MaterialTheme.typography.labelSmall.copy(fontFamily = FontFamily.Monospace),
                    color = MaterialTheme.colorScheme.onSurfaceVariant,
                    modifier = Modifier.clickable { onCopyUid(item.authorUid) },
                )
            }
            val ts = item.publishedAt.ifBlank { item.createdAt }
            if (ts.isNotBlank()) {
                Text(
                    text = ts.take(16),
                    style = MaterialTheme.typography.labelSmall.copy(fontFeatureSettings = "tnum"),
                    color = MaterialTheme.colorScheme.onSurfaceVariant,
                )
            }
        }
        Row(
            modifier = Modifier.fillMaxWidth(),
            verticalAlignment = Alignment.CenterVertically,
            horizontalArrangement = Arrangement.spacedBy(8.dp),
        ) {
            Box(modifier = Modifier.weight(1f)) {
                if (item.starCode.isNotBlank()) {
                    StarCodeActionRow(
                        starCode = item.starCode,
                        onCopy = { onCopyStarCode(item.starCode) },
                        onVisit = { onVisitStarCode(item.starCode) },
                        enabledVisit = item.isStillOpen,
                    )
                } else {
                    Text(
                        text = stringResource(R.string.agg_no_star_code),
                        style = MaterialTheme.typography.labelSmall,
                        color = MaterialTheme.colorScheme.onSurfaceVariant,
                    )
                }
            }
            trailingAction?.invoke()
        }
    }
}

/** 通用星码展示与一键复制 / 一键拜访（直调 `PetitVisitStarCode`）组合条。 */
@Composable
internal fun StarCodeActionRow(
    starCode: String,
    onCopy: () -> Unit,
    onVisit: () -> Unit,
    modifier: Modifier = Modifier,
    enabledVisit: Boolean = true,
) {
    Row(
        modifier = modifier,
        verticalAlignment = Alignment.CenterVertically,
        horizontalArrangement = Arrangement.spacedBy(6.dp),
    ) {
        Surface(
            shape = RoundedCornerShape(MaaTheme.style.radii.inner),
            color = MaterialTheme.colorScheme.surfaceVariant.copy(alpha = 0.65f),
            onClick = onCopy,
        ) {
            Row(
                modifier = Modifier.padding(horizontal = 8.dp, vertical = 5.dp),
                verticalAlignment = Alignment.CenterVertically,
                horizontalArrangement = Arrangement.spacedBy(4.dp),
            ) {
                Text(
                    text = starCode,
                    style = MaterialTheme.typography.labelMedium.copy(
                        fontFamily = FontFamily.Monospace,
                        fontWeight = FontWeight.SemiBold,
                    ),
                    color = MaterialTheme.colorScheme.onSurface,
                )
                Icon(
                    imageVector = Icons.Outlined.ContentCopy,
                    contentDescription = stringResource(R.string.agg_star_code_copy),
                    modifier = Modifier.size(13.dp),
                    tint = MaterialTheme.colorScheme.onSurfaceVariant,
                )
            }
        }
        MaaOutlinedButton(
            onClick = onVisit,
            enabled = enabledVisit,
            contentPadding = PaddingValues(horizontal = 10.dp, vertical = 4.dp),
        ) {
            Icon(
                imageVector = Icons.Outlined.RocketLaunch,
                contentDescription = null,
                modifier = Modifier.size(14.dp),
            )
            Spacer(Modifier.width(4.dp))
            Text(
                text = stringResource(R.string.agg_star_code_visit),
                style = MaterialTheme.typography.labelMedium,
            )
        }
    }
}

@Composable
internal fun LikeButton(
    likes: Int,
    liked: Boolean,
    enabled: Boolean,
    onClick: () -> Unit,
) {
    TextButton(
        onClick = onClick,
        enabled = enabled,
        contentPadding = PaddingValues(horizontal = 8.dp, vertical = 4.dp),
    ) {
        Icon(
            imageVector = if (liked) Icons.Filled.Favorite else Icons.Outlined.FavoriteBorder,
            contentDescription = stringResource(R.string.agg_like_cd),
            tint = if (liked) MaterialTheme.colorScheme.error else MaterialTheme.colorScheme.onSurfaceVariant,
            modifier = Modifier.size(16.dp),
        )
        Spacer(Modifier.width(4.dp))
        Text(
            text = likes.toString(),
            style = MaterialTheme.typography.labelMedium.copy(fontFeatureSettings = "tnum"),
        )
    }
}

private fun formatPriceNumber(price: Double): String =
    if (price == price.roundToInt().toDouble()) {
        price.roundToInt().toString()
    } else {
        String.format(Locale.US, "%.1f", price)
    }

/** 兼容色值表可能存放 `Long`/`Int` ARGB 或 `#RRGGBB` 字符串，安全解析为 Compose [Color]。 */
private fun parseSwatchColor(raw: Any?): Color? = when (raw) {
    is Long -> Color(if ((raw and 0xFF000000L) == 0L) (raw or 0xFF000000L) else raw)
    is Int -> Color(if ((raw and -0x1000000) == 0) (raw or -0x1000000) else raw)
    is String -> {
        val hex = raw.trim().removePrefix("#")
        val parsed = hex.toLongOrNull(16)
        when {
            parsed == null -> null
            hex.length == 6 -> Color(parsed or 0xFF000000L)
            hex.length == 8 -> Color(parsed)
            else -> null
        }
    }

    else -> null
}
