package com.aliothmoon.maafw.ui.aggregator

import androidx.compose.foundation.BorderStroke
import androidx.compose.foundation.horizontalScroll
import androidx.compose.foundation.layout.Arrangement
import androidx.compose.foundation.layout.Box
import androidx.compose.foundation.layout.Column
import androidx.compose.foundation.layout.ColumnScope
import androidx.compose.foundation.layout.Row
import androidx.compose.foundation.layout.RowScope
import androidx.compose.foundation.layout.Spacer
import androidx.compose.foundation.layout.fillMaxWidth
import androidx.compose.foundation.layout.heightIn
import androidx.compose.foundation.layout.padding
import androidx.compose.foundation.layout.size
import androidx.compose.foundation.layout.width
import androidx.compose.foundation.layout.widthIn
import androidx.compose.foundation.rememberScrollState
import androidx.compose.foundation.shape.RoundedCornerShape
import androidx.compose.foundation.text.KeyboardOptions
import androidx.compose.foundation.verticalScroll
import androidx.compose.material.icons.Icons
import androidx.compose.material.icons.outlined.Add
import androidx.compose.material.icons.outlined.Close
import androidx.compose.material.icons.outlined.DeleteOutline
import androidx.compose.material.icons.outlined.DocumentScanner
import androidx.compose.material.icons.outlined.Refresh
import androidx.compose.material.icons.outlined.Star
import androidx.compose.material.icons.outlined.StarOutline
import androidx.compose.material.icons.outlined.Storefront
import androidx.compose.material3.AlertDialog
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
import androidx.compose.runtime.getValue
import androidx.compose.runtime.mutableStateOf
import androidx.compose.runtime.remember
import androidx.compose.runtime.setValue
import androidx.compose.ui.Alignment
import androidx.compose.ui.Modifier
import androidx.compose.ui.platform.LocalConfiguration
import androidx.compose.ui.res.stringResource
import androidx.compose.ui.text.font.FontFamily
import androidx.compose.ui.text.font.FontWeight
import androidx.compose.ui.text.input.KeyboardType
import androidx.compose.ui.text.style.TextOverflow
import androidx.compose.ui.unit.dp
import androidx.compose.ui.window.Dialog
import androidx.compose.ui.window.DialogProperties
import com.aliothmoon.maafw.R
import com.aliothmoon.maafw.aggregator.AggregatorChannel
import com.aliothmoon.maafw.aggregator.AggregatorDataCatalog
import com.aliothmoon.maafw.aggregator.AggregatorFormatting
import com.aliothmoon.maafw.aggregator.AggregatorIdentitiesState
import com.aliothmoon.maafw.aggregator.AggregatorListingItem
import com.aliothmoon.maafw.aggregator.AggregatorMyPost
import com.aliothmoon.maafw.aggregator.AggregatorPublishIdentity
import com.aliothmoon.maafw.aggregator.ConsignmentDraftRow
import com.aliothmoon.maafw.aggregator.FeaturedFlowerDraftRow
import com.aliothmoon.maafw.aggregator.VegetablePriceDraftRow
import com.aliothmoon.maafw.bazaar.MarketChannel
import com.aliothmoon.maafw.bazaar.MarketIssueCode
import com.aliothmoon.maafw.bazaar.splitShopItemNames
import com.aliothmoon.maafw.theme.MaaTheme
import com.aliothmoon.maafw.ui.components.MaaButton
import com.aliothmoon.maafw.ui.components.MaaCard
import com.aliothmoon.maafw.ui.components.MaaChoiceChip
import com.aliothmoon.maafw.ui.components.MaaOutlinedButton
import com.aliothmoon.maafw.ui.components.MaaToneBadge

/**
 * 聚合站全频道发布确认弹窗：
 * - 支持手动录入或接收本地 OCR / `PetitShopItemScan` 预填草稿；
 * - 强制由用户核对并显式点击「确认发布」才发起网络变更，严禁静默自动发布。
 */
@Composable
internal fun AggregatorPublishDialog(
    state: AggregatorPublishUiState,
    identities: AggregatorIdentitiesState,
    onUpdate: ((AggregatorPublishUiState) -> AggregatorPublishUiState) -> Unit,
    onClearDraft: () -> Unit,
    onLaunchShopScan: () -> Unit,
    onOpenOcrImport: () -> Unit,
    onSubmit: () -> Unit,
    onDismiss: () -> Unit,
) {
    val channelName = stringResource(channelLabelRes(state.channel))
    AggregatorDialogShell(
        title = stringResource(R.string.agg_publish_title_fmt, channelName),
        onDismiss = { if (!state.submitting) onDismiss() },
        footer = {
            TextButton(onClick = onClearDraft, enabled = !state.submitting) {
                Text(text = stringResource(R.string.agg_publish_clear_draft))
            }
            Spacer(Modifier.weight(1f))
            TextButton(onClick = onDismiss, enabled = !state.submitting) {
                Text(text = stringResource(R.string.agg_cancel))
            }
            MaaButton(onClick = onSubmit, enabled = !state.submitting) {
                if (state.submitting) {
                    CircularProgressIndicator(
                        modifier = Modifier.size(16.dp),
                        strokeWidth = 2.dp,
                        color = MaterialTheme.colorScheme.onPrimary,
                    )
                    Spacer(Modifier.width(6.dp))
                    Text(text = stringResource(R.string.agg_publish_submitting))
                } else {
                    Text(text = stringResource(R.string.agg_publish_confirm_btn))
                }
            }
        },
    ) {
        Surface(
            color = MaterialTheme.colorScheme.surfaceVariant.copy(alpha = 0.55f),
            shape = RoundedCornerShape(10.dp),
            modifier = Modifier.fillMaxWidth(),
        ) {
            Text(
                text = stringResource(R.string.agg_publish_manual_confirm_hint),
                style = MaterialTheme.typography.bodySmall,
                color = MaterialTheme.colorScheme.onSurfaceVariant,
                modifier = Modifier.padding(10.dp),
            )
        }

        if (state.restoredFromDraft) {
            Text(
                text = stringResource(R.string.agg_publish_draft_restored),
                style = MaterialTheme.typography.labelMedium,
                color = MaterialTheme.colorScheme.primary,
            )
        }

        when (state.channel) {
            AggregatorChannel.SHOP -> {
                val count = splitShopItemNames(state.shopNamesText).size
                Row(
                    modifier = Modifier.fillMaxWidth(),
                    horizontalArrangement = Arrangement.spacedBy(8.dp),
                ) {
                    MaaOutlinedButton(
                        onClick = onLaunchShopScan,
                        enabled = !state.submitting,
                        modifier = Modifier.weight(1f),
                    ) {
                        Icon(Icons.Outlined.Storefront, contentDescription = null, modifier = Modifier.size(16.dp))
                        Spacer(Modifier.width(4.dp))
                        Text(
                            text = stringResource(R.string.agg_publish_prefill_scan),
                            maxLines = 1,
                            overflow = TextOverflow.Ellipsis,
                        )
                    }
                    MaaOutlinedButton(
                        onClick = onOpenOcrImport,
                        enabled = !state.submitting,
                        modifier = Modifier.weight(1f),
                    ) {
                        Icon(Icons.Outlined.DocumentScanner, contentDescription = null, modifier = Modifier.size(16.dp))
                        Spacer(Modifier.width(4.dp))
                        Text(
                            text = stringResource(R.string.agg_publish_prefill_ocr),
                            maxLines = 1,
                            overflow = TextOverflow.Ellipsis,
                        )
                    }
                }
                OutlinedTextField(
                    value = state.shopNamesText,
                    onValueChange = { v -> onUpdate { it.copy(shopNamesText = v) } },
                    label = { Text(text = stringResource(R.string.agg_publish_shop_names_label)) },
                    placeholder = { Text(text = stringResource(R.string.agg_publish_shop_names_hint)) },
                    supportingText = {
                        Text(text = stringResource(R.string.agg_publish_shop_count_fmt, count))
                    },
                    minLines = 4,
                    maxLines = 8,
                    enabled = !state.submitting,
                    modifier = Modifier.fillMaxWidth(),
                )
            }

            AggregatorChannel.VEGETABLE_PRICE -> {
                Row(modifier = Modifier.fillMaxWidth(), horizontalArrangement = Arrangement.End) {
                    MaaOutlinedButton(onClick = onOpenOcrImport, enabled = !state.submitting) {
                        Icon(Icons.Outlined.DocumentScanner, contentDescription = null, modifier = Modifier.size(16.dp))
                        Spacer(Modifier.width(4.dp))
                        Text(text = stringResource(R.string.agg_publish_prefill_ocr))
                    }
                }
                state.vegetableRows.forEachIndexed { idx, row ->
                    val range = AggregatorDataCatalog.CROP_PRICE_RANGES[row.cropName]
                    MaaCard {
                        Row(
                            modifier = Modifier.fillMaxWidth(),
                            horizontalArrangement = Arrangement.SpaceBetween,
                            verticalAlignment = Alignment.CenterVertically,
                        ) {
                            Text(
                                text = "#${idx + 1}",
                                style = MaterialTheme.typography.labelMedium,
                                fontWeight = FontWeight.Bold,
                            )
                            if (state.vegetableRows.size > 1) {
                                IconButton(
                                    onClick = {
                                        onUpdate { prev ->
                                            prev.copy(vegetableRows = prev.vegetableRows.filterIndexed { i, _ -> i != idx })
                                        }
                                    },
                                    enabled = !state.submitting,
                                ) {
                                    Icon(
                                        imageVector = Icons.Outlined.DeleteOutline,
                                        contentDescription = stringResource(R.string.agg_publish_remove_row),
                                        modifier = Modifier.size(18.dp),
                                    )
                                }
                            }
                        }
                        Row(
                            modifier = Modifier
                                .fillMaxWidth()
                                .horizontalScroll(rememberScrollState()),
                            horizontalArrangement = Arrangement.spacedBy(6.dp),
                        ) {
                            AggregatorDataCatalog.DEFAULT_VEGETABLE_CROPS.forEach { crop ->
                                MaaChoiceChip(
                                    label = crop,
                                    selected = row.cropName == crop,
                                    enabled = !state.submitting,
                                    onClick = {
                                        onUpdate { prev ->
                                            prev.copy(
                                                vegetableRows = prev.vegetableRows.mapIndexed { i, r ->
                                                    if (i == idx) r.copy(cropName = crop) else r
                                                },
                                            )
                                        }
                                    },
                                )
                            }
                        }
                        Row(
                            modifier = Modifier.fillMaxWidth(),
                            horizontalArrangement = Arrangement.spacedBy(8.dp),
                        ) {
                            OutlinedTextField(
                                value = row.price,
                                onValueChange = { v ->
                                    if (v.all { it.isDigit() } && v.length <= 4) {
                                        onUpdate { prev ->
                                            prev.copy(
                                                vegetableRows = prev.vegetableRows.mapIndexed { i, r ->
                                                    if (i == idx) r.copy(price = v) else r
                                                },
                                            )
                                        }
                                    }
                                },
                                label = { Text(text = stringResource(R.string.agg_publish_price_label)) },
                                placeholder = {
                                    Text(text = range?.let { "${it.first}-${it.last}" }.orEmpty())
                                },
                                singleLine = true,
                                keyboardOptions = KeyboardOptions(keyboardType = KeyboardType.Number),
                                enabled = !state.submitting,
                                modifier = Modifier.weight(1f),
                            )
                            OutlinedTextField(
                                value = row.starCode,
                                onValueChange = { v ->
                                    val clean = AggregatorFormatting.normalizeStarCode(v)
                                    onUpdate { prev ->
                                        prev.copy(
                                            vegetableRows = prev.vegetableRows.mapIndexed { i, r ->
                                                if (i == idx) r.copy(starCode = clean) else r
                                            },
                                        )
                                    }
                                },
                                label = { Text(text = stringResource(R.string.agg_identity_star_code)) },
                                singleLine = true,
                                enabled = !state.submitting,
                                modifier = Modifier.weight(1f),
                            )
                        }
                        OutlinedTextField(
                            value = row.note,
                            onValueChange = { v ->
                                onUpdate { prev ->
                                    prev.copy(
                                        vegetableRows = prev.vegetableRows.mapIndexed { i, r ->
                                            if (i == idx) r.copy(note = v.take(200)) else r
                                        },
                                    )
                                }
                            },
                            label = { Text(text = stringResource(R.string.agg_publish_note_label)) },
                            singleLine = true,
                            enabled = !state.submitting,
                            modifier = Modifier.fillMaxWidth(),
                        )
                    }
                }
                if (state.vegetableRows.size < 20) {
                    TextButton(
                        onClick = {
                            val last = state.vegetableRows.lastOrNull()
                            onUpdate { prev ->
                                prev.copy(
                                    vegetableRows = prev.vegetableRows + VegetablePriceDraftRow(
                                        starCode = last?.starCode ?: prev.identity.starCode,
                                        authorName = last?.authorName ?: prev.identity.authorName,
                                        gameUid = last?.gameUid ?: prev.identity.authorUid,
                                        cropName = AggregatorDataCatalog.DEFAULT_VEGETABLE_CROPS.firstOrNull().orEmpty(),
                                        price = "",
                                        note = "",
                                    ),
                                )
                            }
                        },
                        enabled = !state.submitting,
                    ) {
                        Icon(Icons.Outlined.Add, contentDescription = null, modifier = Modifier.size(16.dp))
                        Spacer(Modifier.width(4.dp))
                        Text(text = stringResource(R.string.agg_publish_add_row))
                    }
                }
            }

            AggregatorChannel.FEATURED_FLOWER -> {
                state.flowerRows.forEachIndexed { idx, row ->
                    MaaCard {
                        Row(
                            modifier = Modifier
                                .fillMaxWidth()
                                .horizontalScroll(rememberScrollState()),
                            horizontalArrangement = Arrangement.spacedBy(6.dp),
                        ) {
                            AggregatorDataCatalog.FEATURED_FLOWER_TYPES.forEach { flower ->
                                MaaChoiceChip(
                                    label = flower,
                                    selected = row.flower == flower,
                                    enabled = !state.submitting,
                                    onClick = {
                                        onUpdate { prev ->
                                            prev.copy(
                                                flowerRows = prev.flowerRows.mapIndexed { i, r ->
                                                    if (i == idx) r.copy(flower = flower) else r
                                                },
                                            )
                                        }
                                    },
                                )
                            }
                        }
                        Row(
                            modifier = Modifier.fillMaxWidth(),
                            verticalAlignment = Alignment.CenterVertically,
                            horizontalArrangement = Arrangement.spacedBy(8.dp),
                        ) {
                            OutlinedTextField(
                                value = row.starCode,
                                onValueChange = { v ->
                                    val clean = AggregatorFormatting.normalizeStarCode(v)
                                    onUpdate { prev ->
                                        prev.copy(
                                            flowerRows = prev.flowerRows.mapIndexed { i, r ->
                                                if (i == idx) r.copy(starCode = clean) else r
                                            },
                                        )
                                    }
                                },
                                label = { Text(text = stringResource(R.string.agg_identity_star_code)) },
                                singleLine = true,
                                enabled = !state.submitting,
                                modifier = Modifier.weight(1f),
                            )
                            if (state.flowerRows.size > 1) {
                                IconButton(
                                    onClick = {
                                        onUpdate { prev ->
                                            prev.copy(flowerRows = prev.flowerRows.filterIndexed { i, _ -> i != idx })
                                        }
                                    },
                                    enabled = !state.submitting,
                                ) {
                                    Icon(
                                        imageVector = Icons.Outlined.DeleteOutline,
                                        contentDescription = stringResource(R.string.agg_publish_remove_row),
                                    )
                                }
                            }
                        }
                    }
                }
                if (state.flowerRows.size < 20) {
                    TextButton(
                        onClick = {
                            onUpdate { prev ->
                                prev.copy(
                                    flowerRows = prev.flowerRows + FeaturedFlowerDraftRow(
                                        flower = AggregatorDataCatalog.FEATURED_FLOWER_TYPES.firstOrNull().orEmpty(),
                                        starCode = prev.identity.starCode,
                                    ),
                                )
                            }
                        },
                        enabled = !state.submitting,
                    ) {
                        Icon(Icons.Outlined.Add, contentDescription = null, modifier = Modifier.size(16.dp))
                        Spacer(Modifier.width(4.dp))
                        Text(text = stringResource(R.string.agg_publish_add_row))
                    }
                }
            }

            AggregatorChannel.CONSIGNMENT -> {
                state.consignmentRows.forEachIndexed { idx, row ->
                    Row(
                        modifier = Modifier.fillMaxWidth(),
                        verticalAlignment = Alignment.CenterVertically,
                        horizontalArrangement = Arrangement.spacedBy(8.dp),
                    ) {
                        OutlinedTextField(
                            value = row.itemName,
                            onValueChange = { v ->
                                onUpdate { prev ->
                                    prev.copy(
                                        consignmentRows = prev.consignmentRows.mapIndexed { i, r ->
                                            if (i == idx) r.copy(itemName = v.take(30)) else r
                                        },
                                    )
                                }
                            },
                            label = { Text(text = stringResource(R.string.agg_publish_item_name_label)) },
                            singleLine = true,
                            enabled = !state.submitting,
                            modifier = Modifier.weight(1f),
                        )
                        OutlinedTextField(
                            value = row.itemCount,
                            onValueChange = { v ->
                                if (v.all { it.isDigit() } && v.length <= 4) {
                                    onUpdate { prev ->
                                        prev.copy(
                                            consignmentRows = prev.consignmentRows.mapIndexed { i, r ->
                                                if (i == idx) r.copy(itemCount = v) else r
                                            },
                                        )
                                    }
                                }
                            },
                            label = { Text(text = stringResource(R.string.agg_publish_item_count_label)) },
                            singleLine = true,
                            keyboardOptions = KeyboardOptions(keyboardType = KeyboardType.Number),
                            enabled = !state.submitting,
                            modifier = Modifier.width(84.dp),
                        )
                        if (state.consignmentRows.size > 1) {
                            IconButton(
                                onClick = {
                                    onUpdate { prev ->
                                        prev.copy(consignmentRows = prev.consignmentRows.filterIndexed { i, _ -> i != idx })
                                    }
                                },
                                enabled = !state.submitting,
                            ) {
                                Icon(
                                    imageVector = Icons.Outlined.DeleteOutline,
                                    contentDescription = stringResource(R.string.agg_publish_remove_row),
                                )
                            }
                        }
                    }
                }
                if (state.consignmentRows.size < 20) {
                    TextButton(
                        onClick = {
                            onUpdate { prev ->
                                prev.copy(consignmentRows = prev.consignmentRows + ConsignmentDraftRow("", "1"))
                            }
                        },
                        enabled = !state.submitting,
                    ) {
                        Icon(Icons.Outlined.Add, contentDescription = null, modifier = Modifier.size(16.dp))
                        Spacer(Modifier.width(4.dp))
                        Text(text = stringResource(R.string.agg_publish_add_row))
                    }
                }
            }

            AggregatorChannel.WANTED -> {
                Row(
                    modifier = Modifier.fillMaxWidth(),
                    horizontalArrangement = Arrangement.spacedBy(8.dp),
                ) {
                    OutlinedTextField(
                        value = state.wantedItemName,
                        onValueChange = { v -> onUpdate { it.copy(wantedItemName = v.take(30)) } },
                        label = { Text(text = stringResource(R.string.agg_publish_item_name_label)) },
                        singleLine = true,
                        enabled = !state.submitting,
                        modifier = Modifier.weight(1f),
                    )
                    OutlinedTextField(
                        value = state.wantedItemCount,
                        onValueChange = { v ->
                            if (v.all { it.isDigit() } && v.length <= 4) {
                                onUpdate { it.copy(wantedItemCount = v) }
                            }
                        },
                        label = { Text(text = stringResource(R.string.agg_publish_item_count_label)) },
                        singleLine = true,
                        keyboardOptions = KeyboardOptions(keyboardType = KeyboardType.Number),
                        enabled = !state.submitting,
                        modifier = Modifier.width(84.dp),
                    )
                }
                OutlinedTextField(
                    value = state.wantedPostUrl,
                    onValueChange = { v -> onUpdate { it.copy(wantedPostUrl = v.take(512)) } },
                    label = { Text(text = stringResource(R.string.agg_publish_post_url_label)) },
                    placeholder = { Text(text = "https://") },
                    singleLine = true,
                    enabled = !state.submitting,
                    modifier = Modifier.fillMaxWidth(),
                )
            }
        }

        // 商店 / 寄卖 / 求购共用发布身份区（支持多身份快切）
        if (state.channel != AggregatorChannel.VEGETABLE_PRICE &&
            state.channel != AggregatorChannel.FEATURED_FLOWER
        ) {
            if (identities.profiles.size > 1) {
                Row(
                    modifier = Modifier
                        .fillMaxWidth()
                        .horizontalScroll(rememberScrollState()),
                    horizontalArrangement = Arrangement.spacedBy(6.dp),
                ) {
                    identities.profiles.forEach { profile ->
                        val title = profile.label.ifBlank { profile.authorName.ifBlank { profile.starCode } }
                        MaaChoiceChip(
                            label = title,
                            selected = state.identity.starCode == profile.starCode &&
                                state.identity.authorName == profile.authorName,
                            enabled = !state.submitting,
                            onClick = {
                                onUpdate {
                                    it.copy(
                                        identity = AggregatorPublishIdentity(
                                            starCode = profile.starCode,
                                            authorName = profile.authorName,
                                            authorUid = profile.authorUid,
                                        ),
                                    )
                                }
                            },
                        )
                    }
                }
            }
            PublishIdentityFields(
                identity = state.identity,
                enabled = !state.submitting,
                onChange = { next -> onUpdate { it.copy(identity = next) } },
            )
        }

        state.validationErrorRes?.let { errRes ->
            Text(
                text = stringResource(errRes),
                style = MaterialTheme.typography.bodySmall,
                color = MaterialTheme.colorScheme.error,
            )
        }
        state.errorText?.takeIf { it.isNotBlank() }?.let { err ->
            Text(
                text = err,
                style = MaterialTheme.typography.bodySmall,
                color = MaterialTheme.colorScheme.error,
            )
        }
    }
}

@Composable
private fun PublishIdentityFields(
    identity: AggregatorPublishIdentity,
    enabled: Boolean,
    onChange: (AggregatorPublishIdentity) -> Unit,
) {
    Column(verticalArrangement = Arrangement.spacedBy(8.dp)) {
        OutlinedTextField(
            value = identity.starCode,
            onValueChange = { v -> onChange(identity.copy(starCode = AggregatorFormatting.normalizeStarCode(v))) },
            label = { Text(text = stringResource(R.string.agg_identity_star_code)) },
            singleLine = true,
            enabled = enabled,
            modifier = Modifier.fillMaxWidth(),
        )
        Row(
            modifier = Modifier.fillMaxWidth(),
            horizontalArrangement = Arrangement.spacedBy(8.dp),
        ) {
            OutlinedTextField(
                value = identity.authorName,
                onValueChange = { v -> onChange(identity.copy(authorName = v.take(30))) },
                label = { Text(text = stringResource(R.string.agg_identity_author_name)) },
                singleLine = true,
                enabled = enabled,
                modifier = Modifier.weight(1f),
            )
            OutlinedTextField(
                value = identity.authorUid,
                onValueChange = { v ->
                    if (v.all { it.isDigit() } && v.length <= 9) {
                        onChange(identity.copy(authorUid = v))
                    }
                },
                label = { Text(text = stringResource(R.string.agg_identity_author_uid)) },
                singleLine = true,
                keyboardOptions = KeyboardOptions(keyboardType = KeyboardType.Number),
                enabled = enabled,
                modifier = Modifier.weight(1f),
            )
        }
    }
}

/** 我的发布弹窗：展示本机 Owner Token 对应帖子并支持一键下架 / 删除。 */
@Composable
internal fun AggregatorMyPostsDialog(
    state: AggregatorMyPostsState,
    onRefresh: () -> Unit,
    onDelist: (AggregatorMyPost) -> Unit,
    onDismiss: () -> Unit,
) {
    var confirmPost by remember { mutableStateOf<AggregatorMyPost?>(null) }
    val palette = MaaTheme.palette

    AggregatorDialogShell(
        title = stringResource(R.string.agg_my_posts_title),
        onDismiss = onDismiss,
        footer = {
            TextButton(onClick = onRefresh, enabled = !state.loading) {
                Icon(Icons.Outlined.Refresh, contentDescription = null, modifier = Modifier.size(16.dp))
                Spacer(Modifier.width(4.dp))
                Text(text = stringResource(R.string.agg_action_refresh))
            }
            Spacer(Modifier.weight(1f))
            TextButton(onClick = onDismiss) {
                Text(text = stringResource(R.string.agg_close))
            }
        },
    ) {
        Text(
            text = stringResource(R.string.agg_my_posts_hint),
            style = MaterialTheme.typography.bodySmall,
            color = MaterialTheme.colorScheme.onSurfaceVariant,
        )

        if (state.loading && state.posts.isEmpty()) {
            Box(modifier = Modifier.fillMaxWidth().padding(vertical = 24.dp), contentAlignment = Alignment.Center) {
                CircularProgressIndicator()
            }
        } else if (!state.errorMessage.isNullOrBlank()) {
            Text(
                text = stringResource(R.string.agg_error_load_fmt, state.errorMessage),
                style = MaterialTheme.typography.bodySmall,
                color = MaterialTheme.colorScheme.error,
            )
        } else if (state.posts.isEmpty()) {
            Text(
                text = stringResource(R.string.agg_my_posts_empty),
                style = MaterialTheme.typography.bodyMedium,
                color = MaterialTheme.colorScheme.onSurfaceVariant,
                modifier = Modifier.padding(vertical = 20.dp),
            )
        } else {
            val grouped = state.posts.groupBy { it.channel }
            AggregatorChannel.entries.forEach { ch ->
                val list = grouped[ch].orEmpty()
                if (list.isNotEmpty()) {
                    Text(
                        text = "${stringResource(channelLabelRes(ch))} (${list.size})",
                        style = MaterialTheme.typography.labelLarge,
                        fontWeight = FontWeight.SemiBold,
                        color = MaterialTheme.colorScheme.primary,
                    )
                    list.forEach { post ->
                        val busy = post.key in state.busyKeys
                        MaaCard {
                            Row(
                                modifier = Modifier.fillMaxWidth(),
                                verticalAlignment = Alignment.CenterVertically,
                                horizontalArrangement = Arrangement.spacedBy(8.dp),
                            ) {
                                Column(modifier = Modifier.weight(1f), verticalArrangement = Arrangement.spacedBy(2.dp)) {
                                    Text(
                                        text = post.name.ifBlank { stringResource(R.string.agg_unnamed) },
                                        style = MaterialTheme.typography.bodyMedium,
                                        fontWeight = FontWeight.SemiBold,
                                    )
                                    Row(horizontalArrangement = Arrangement.spacedBy(6.dp)) {
                                        if (post.starCode.isNotBlank()) {
                                            Text(
                                                text = post.starCode,
                                                style = MaterialTheme.typography.labelSmall.copy(fontFamily = FontFamily.Monospace),
                                                color = MaterialTheme.colorScheme.onSurfaceVariant,
                                            )
                                        }
                                        if (post.pending) {
                                            MaaToneBadge(text = stringResource(R.string.agg_status_pending), tone = palette.warning)
                                        } else if (post.ended) {
                                            MaaToneBadge(text = stringResource(R.string.agg_status_completed), tone = palette.neutral)
                                        }
                                    }
                                }
                                if (!post.ended && post.channel.supportsDelist) {
                                    if (!post.ownerToken.isNullOrBlank()) {
                                        MaaOutlinedButton(
                                            onClick = { confirmPost = post },
                                            enabled = !busy,
                                        ) {
                                            Text(text = stringResource(R.string.agg_my_posts_delist))
                                        }
                                    } else {
                                        Text(
                                            text = stringResource(R.string.agg_my_posts_no_token),
                                            style = MaterialTheme.typography.labelSmall,
                                            color = MaterialTheme.colorScheme.onSurfaceVariant,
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

    confirmPost?.let { target ->
        AggregatorConfirmDialog(
            title = stringResource(R.string.agg_my_posts_delist),
            message = stringResource(R.string.agg_my_posts_delist_confirm_fmt, target.name.ifBlank { target.id }),
            onConfirm = {
                onDelist(target)
                confirmPost = null
            },
            onDismiss = { confirmPost = null },
        )
    }
}

/** 发布身份管理弹窗：本机保存多组星码/昵称/UID，并支持切换默认身份。 */
@Composable
internal fun AggregatorIdentityDialog(
    identitiesState: AggregatorIdentitiesState,
    onSaveProfile: (
        existingId: String?,
        label: String,
        starCode: String,
        authorName: String,
        authorUid: String,
        setAsDefault: Boolean,
    ) -> Int?,
    onRemoveProfile: (String) -> Unit,
    onSetDefault: (String) -> Unit,
    onDismiss: () -> Unit,
) {
    var editingId by remember { mutableStateOf<String?>(null) }
    var label by remember { mutableStateOf("") }
    var starCode by remember { mutableStateOf("") }
    var authorName by remember { mutableStateOf("") }
    var authorUid by remember { mutableStateOf("") }
    var errorRes by remember { mutableStateOf<Int?>(null) }

    AggregatorDialogShell(
        title = stringResource(R.string.agg_identity_dialog_title),
        onDismiss = onDismiss,
        footer = {
            Spacer(Modifier.weight(1f))
            TextButton(onClick = onDismiss) {
                Text(text = stringResource(R.string.agg_close))
            }
        },
    ) {
        Text(
            text = stringResource(R.string.agg_identity_dialog_hint),
            style = MaterialTheme.typography.bodySmall,
            color = MaterialTheme.colorScheme.onSurfaceVariant,
        )

        if (identitiesState.profiles.isEmpty()) {
            Text(
                text = stringResource(R.string.agg_identity_empty),
                style = MaterialTheme.typography.bodySmall,
                color = MaterialTheme.colorScheme.onSurfaceVariant,
            )
        } else {
            identitiesState.profiles.forEach { profile ->
                val isDefault = profile.id == identitiesState.defaultId
                MaaCard {
                    Row(
                        modifier = Modifier.fillMaxWidth(),
                        verticalAlignment = Alignment.CenterVertically,
                        horizontalArrangement = Arrangement.spacedBy(8.dp),
                    ) {
                        Column(modifier = Modifier.weight(1f), verticalArrangement = Arrangement.spacedBy(2.dp)) {
                            Row(
                                verticalAlignment = Alignment.CenterVertically,
                                horizontalArrangement = Arrangement.spacedBy(6.dp),
                            ) {
                                Text(
                                    text = profile.label.ifBlank { profile.authorName.ifBlank { profile.starCode } },
                                    style = MaterialTheme.typography.bodyMedium,
                                    fontWeight = FontWeight.SemiBold,
                                )
                                if (isDefault) {
                                    MaaToneBadge(
                                        text = stringResource(R.string.agg_identity_default_badge),
                                        tone = MaaTheme.palette.success,
                                    )
                                }
                            }
                            Text(
                                text = listOfNotNull(
                                    profile.starCode.takeIf { it.isNotBlank() },
                                    profile.authorName.takeIf { it.isNotBlank() },
                                    profile.authorUid.takeIf { it.isNotBlank() }?.let { "UID ${AggregatorFormatting.maskUid(it)}" },
                                ).joinToString(" · "),
                                style = MaterialTheme.typography.labelSmall,
                                color = MaterialTheme.colorScheme.onSurfaceVariant,
                            )
                        }
                        if (!isDefault) {
                            IconButton(onClick = { onSetDefault(profile.id) }) {
                                Icon(
                                    imageVector = Icons.Outlined.StarOutline,
                                    contentDescription = stringResource(R.string.agg_identity_set_default),
                                )
                            }
                        } else {
                            Icon(
                                imageVector = Icons.Outlined.Star,
                                contentDescription = null,
                                tint = MaterialTheme.colorScheme.primary,
                                modifier = Modifier.size(20.dp),
                            )
                        }
                        IconButton(onClick = { onRemoveProfile(profile.id) }) {
                            Icon(
                                imageVector = Icons.Outlined.DeleteOutline,
                                contentDescription = stringResource(R.string.agg_delete),
                            )
                        }
                    }
                }
            }
        }

        HorizontalDivider(color = MaterialTheme.colorScheme.outlineVariant)

        OutlinedTextField(
            value = label,
            onValueChange = { label = it.take(20); errorRes = null },
            label = { Text(text = stringResource(R.string.agg_identity_label)) },
            singleLine = true,
            modifier = Modifier.fillMaxWidth(),
        )
        PublishIdentityFields(
            identity = AggregatorPublishIdentity(starCode, authorName, authorUid),
            enabled = true,
            onChange = { next ->
                starCode = next.starCode
                authorName = next.authorName
                authorUid = next.authorUid
                errorRes = null
            },
        )
        errorRes?.let { res ->
            Text(
                text = stringResource(res),
                style = MaterialTheme.typography.bodySmall,
                color = MaterialTheme.colorScheme.error,
            )
        }
        MaaButton(
            onClick = {
                val err = onSaveProfile(
                    editingId,
                    label,
                    starCode,
                    authorName,
                    authorUid,
                    identitiesState.profiles.isEmpty(),
                )
                if (err != null) {
                    errorRes = err
                } else {
                    editingId = null
                    label = ""
                    starCode = ""
                    authorName = ""
                    authorUid = ""
                    errorRes = null
                }
            },
            modifier = Modifier.fillMaxWidth(),
        ) {
            Icon(Icons.Outlined.Add, contentDescription = null, modifier = Modifier.size(16.dp))
            Spacer(Modifier.width(6.dp))
            Text(text = stringResource(R.string.agg_identity_add))
        }
    }
}

/** 分享图离线 OCR 导入弹窗（复用 `MarketImageParse` + `MarketImportKernel`，仅预填草稿不静默发布）。 */
@Composable
internal fun AggregatorOcrImportDialog(
    state: AggregatorOcrImportState,
    onSelectChannel: (MarketChannel) -> Unit,
    onPickImage: () -> Unit,
    onClear: () -> Unit,
    onApplyToDraft: () -> Unit,
    onDismiss: () -> Unit,
) {
    val scheme = MaterialTheme.colorScheme
    AggregatorDialogShell(
        title = stringResource(R.string.agg_ocr_dialog_title),
        onDismiss = onDismiss,
        footer = {
            if (state.hasResult && !state.parsing) {
                TextButton(onClick = onClear) {
                    Text(text = stringResource(R.string.agg_publish_clear_draft))
                }
            }
            Spacer(Modifier.weight(1f))
            TextButton(onClick = onDismiss) {
                Text(text = stringResource(R.string.agg_close))
            }
        },
    ) {
        Text(
            text = stringResource(R.string.agg_ocr_dialog_hint),
            style = MaterialTheme.typography.bodySmall,
            color = scheme.onSurfaceVariant,
        )

        Row(
            modifier = Modifier.fillMaxWidth(),
            horizontalArrangement = Arrangement.spacedBy(8.dp),
        ) {
            MaaChoiceChip(
                label = stringResource(R.string.agg_channel_shop),
                selected = state.channel == MarketChannel.SHOP,
                enabled = !state.parsing,
                onClick = { onSelectChannel(MarketChannel.SHOP) },
            )
            MaaChoiceChip(
                label = stringResource(R.string.agg_channel_vegetable),
                selected = state.channel == MarketChannel.VEGETABLE_PRICE,
                enabled = !state.parsing,
                onClick = { onSelectChannel(MarketChannel.VEGETABLE_PRICE) },
            )
        }

        MaaButton(
            onClick = onPickImage,
            enabled = !state.parsing,
            modifier = Modifier.fillMaxWidth(),
        ) {
            if (state.parsing) {
                CircularProgressIndicator(
                    modifier = Modifier.size(16.dp),
                    strokeWidth = 2.dp,
                    color = scheme.onPrimary,
                )
                Spacer(Modifier.width(8.dp))
                Text(text = stringResource(R.string.agg_ocr_parsing))
            } else {
                Icon(Icons.Outlined.DocumentScanner, contentDescription = null, modifier = Modifier.size(18.dp))
                Spacer(Modifier.width(8.dp))
                Text(
                    text = stringResource(
                        if (state.hasResult) R.string.agg_ocr_repick_image else R.string.agg_ocr_pick_image,
                    ),
                )
            }
        }

        state.engineError?.takeIf { it.isNotBlank() }?.let { err ->
            Surface(
                modifier = Modifier.fillMaxWidth(),
                shape = RoundedCornerShape(10.dp),
                color = scheme.errorContainer,
            ) {
                Text(
                    text = err,
                    style = MaterialTheme.typography.bodySmall,
                    color = scheme.onErrorContainer,
                    modifier = Modifier.padding(10.dp),
                )
            }
        }

        if (state.issues.isNotEmpty()) {
            Column(verticalArrangement = Arrangement.spacedBy(6.dp)) {
                state.issues.forEach { issue ->
                    Surface(
                        modifier = Modifier.fillMaxWidth(),
                        shape = RoundedCornerShape(10.dp),
                        color = if (issue.isFatal) scheme.errorContainer else scheme.tertiaryContainer,
                    ) {
                        Text(
                            text = formatOcrIssueText(issue.code),
                            style = MaterialTheme.typography.bodySmall,
                            color = if (issue.isFatal) scheme.onErrorContainer else scheme.onTertiaryContainer,
                            modifier = Modifier.padding(10.dp),
                        )
                    }
                }
            }
        }

        if (state.payload != null) {
            if (state.owner.starCode.isNotBlank() || state.owner.authorName.isNotBlank()) {
                MaaCard {
                    Text(
                        text = listOfNotNull(
                            state.owner.starCode.takeIf { it.isNotBlank() },
                            state.owner.authorName.takeIf { it.isNotBlank() },
                            state.owner.gameUid.takeIf { it.isNotBlank() }?.let { "UID ${AggregatorFormatting.maskUid(it)}" },
                        ).joinToString(" · "),
                        style = MaterialTheme.typography.bodySmall,
                        fontWeight = FontWeight.SemiBold,
                    )
                }
            }
            if (state.channel == MarketChannel.SHOP && state.shopNames.isNotEmpty()) {
                MaaCard {
                    Column(verticalArrangement = Arrangement.spacedBy(4.dp)) {
                        state.shopNames.forEachIndexed { idx, name ->
                            Text(text = "${idx + 1}. $name", style = MaterialTheme.typography.bodySmall)
                        }
                    }
                }
            }
            if (state.channel == MarketChannel.VEGETABLE_PRICE && state.vegetableRows.isNotEmpty()) {
                MaaCard {
                    Column(verticalArrangement = Arrangement.spacedBy(4.dp)) {
                        state.vegetableRows.forEach { row ->
                            Row(
                                modifier = Modifier.fillMaxWidth(),
                                horizontalArrangement = Arrangement.SpaceBetween,
                            ) {
                                Text(text = row.cropName, style = MaterialTheme.typography.bodyMedium)
                                Text(
                                    text = stringResource(R.string.agg_price_fmt, row.price),
                                    style = MaterialTheme.typography.bodyMedium.copy(fontFeatureSettings = "tnum"),
                                    fontWeight = FontWeight.Bold,
                                    color = scheme.primary,
                                )
                            }
                        }
                    }
                }
            }
            if (state.canApplyToDraft) {
                MaaButton(
                    onClick = onApplyToDraft,
                    modifier = Modifier.fillMaxWidth(),
                ) {
                    Text(text = stringResource(R.string.agg_ocr_apply_draft))
                }
            }
        }
    }
}

/** 格连商店单品全量在售卖家列表弹窗。 */
@Composable
internal fun AggregatorShopSellersDialog(
    state: AggregatorShopSellersState,
    writable: Boolean,
    likedKeys: Set<String>,
    busyActionKeys: Set<String>,
    onCopyStarCode: (String) -> Unit,
    onVisitStarCode: (String) -> Unit,
    onLike: (AggregatorListingItem) -> Unit,
    onLoadMore: () -> Unit,
    onDismiss: () -> Unit,
) {
    AggregatorDialogShell(
        title = stringResource(R.string.agg_shop_sellers_dialog_title_fmt, state.itemName),
        onDismiss = onDismiss,
        footer = {
            Spacer(Modifier.weight(1f))
            TextButton(onClick = onDismiss) {
                Text(text = stringResource(R.string.agg_close))
            }
        },
    ) {
        if (state.loading && state.sellers.isEmpty()) {
            Box(modifier = Modifier.fillMaxWidth().padding(vertical = 24.dp), contentAlignment = Alignment.Center) {
                CircularProgressIndicator()
            }
        } else if (state.sellers.isEmpty()) {
            Text(
                text = stringResource(R.string.agg_shop_sellers_empty),
                style = MaterialTheme.typography.bodySmall,
                color = MaterialTheme.colorScheme.onSurfaceVariant,
            )
        } else {
            state.sellers.forEach { seller ->
                MaaCard {
                    if (seller.authorName.isNotBlank()) {
                        Text(
                            text = seller.authorName,
                            style = MaterialTheme.typography.bodySmall,
                            color = MaterialTheme.colorScheme.onSurfaceVariant,
                        )
                    }
                    if (seller.notes.isNotBlank()) {
                        Text(
                            text = seller.notes,
                            style = MaterialTheme.typography.bodySmall,
                            maxLines = 2,
                            overflow = TextOverflow.Ellipsis,
                        )
                    }
                    Row(
                        modifier = Modifier.fillMaxWidth(),
                        verticalAlignment = Alignment.CenterVertically,
                        horizontalArrangement = Arrangement.SpaceBetween,
                    ) {
                        if (seller.starCode.isNotBlank()) {
                            StarCodeActionRow(
                                starCode = seller.starCode,
                                onCopy = { onCopyStarCode(seller.starCode) },
                                onVisit = { onVisitStarCode(seller.starCode) },
                            )
                        }
                        if (writable && seller.id.isNotBlank()) {
                            val busy = "like:${seller.channel.wireId}:${seller.id}" in busyActionKeys
                            LikeButton(
                                likes = seller.likes,
                                liked = seller.likeKey in likedKeys,
                                enabled = !busy,
                                onClick = { onLike(seller) },
                            )
                        }
                    }
                }
            }
            if (state.nextOffset != null) {
                MaaOutlinedButton(
                    onClick = onLoadMore,
                    enabled = !state.loading,
                    modifier = Modifier.fillMaxWidth(),
                ) {
                    Text(
                        text = stringResource(
                            if (state.loading) R.string.agg_loading_more else R.string.agg_load_more,
                        ),
                    )
                }
            }
        }
        state.error?.let { err ->
            Text(
                text = stringResource(R.string.agg_error_load_fmt, err.message.ifBlank { err.code.name }),
                style = MaterialTheme.typography.bodySmall,
                color = MaterialTheme.colorScheme.error,
            )
        }
    }
}

@Composable
internal fun AggregatorConfirmDialog(
    title: String,
    message: String,
    onConfirm: () -> Unit,
    onDismiss: () -> Unit,
) {
    AlertDialog(
        onDismissRequest = onDismiss,
        title = { Text(text = title) },
        text = { Text(text = message) },
        confirmButton = {
            TextButton(onClick = onConfirm) {
                Text(text = stringResource(R.string.agg_confirm))
            }
        },
        dismissButton = {
            TextButton(onClick = onDismiss) {
                Text(text = stringResource(R.string.agg_cancel))
            }
        },
    )
}

@Composable
private fun AggregatorDialogShell(
    title: String,
    onDismiss: () -> Unit,
    footer: @Composable RowScope.() -> Unit,
    content: @Composable ColumnScope.() -> Unit,
) {
    val scheme = MaterialTheme.colorScheme
    val maxHeight = (LocalConfiguration.current.screenHeightDp * 0.86f).coerceAtLeast(360f).dp
    Dialog(onDismissRequest = onDismiss, properties = DialogProperties(usePlatformDefaultWidth = false)) {
        Surface(
            modifier = Modifier
                .fillMaxWidth(0.94f)
                .widthIn(max = 580.dp)
                .heightIn(max = maxHeight),
            shape = RoundedCornerShape(20.dp),
            color = scheme.surface,
            tonalElevation = 6.dp,
            border = BorderStroke(1.dp, scheme.outlineVariant),
        ) {
            Column(modifier = Modifier.fillMaxWidth()) {
                Row(
                    modifier = Modifier
                        .fillMaxWidth()
                        .padding(start = 16.dp, end = 8.dp, top = 12.dp, bottom = 10.dp),
                    verticalAlignment = Alignment.CenterVertically,
                    horizontalArrangement = Arrangement.SpaceBetween,
                ) {
                    Text(
                        text = title,
                        style = MaterialTheme.typography.titleMedium,
                        fontWeight = FontWeight.Bold,
                        maxLines = 1,
                        overflow = TextOverflow.Ellipsis,
                        modifier = Modifier.weight(1f),
                    )
                    IconButton(onClick = onDismiss) {
                        Icon(
                            imageVector = Icons.Outlined.Close,
                            contentDescription = stringResource(R.string.agg_close),
                        )
                    }
                }
                HorizontalDivider(color = scheme.outlineVariant)
                Column(
                    modifier = Modifier
                        .weight(1f, fill = false)
                        .fillMaxWidth()
                        .verticalScroll(rememberScrollState())
                        .padding(16.dp),
                    verticalArrangement = Arrangement.spacedBy(12.dp),
                ) {
                    content()
                }
                HorizontalDivider(color = scheme.outlineVariant)
                Row(
                    modifier = Modifier
                        .fillMaxWidth()
                        .padding(horizontal = 16.dp, vertical = 8.dp),
                    verticalAlignment = Alignment.CenterVertically,
                    horizontalArrangement = Arrangement.spacedBy(8.dp),
                ) {
                    footer()
                }
            }
        }
    }
}

@Composable
private fun formatOcrIssueText(code: MarketIssueCode): String = when (code) {
    MarketIssueCode.NOT_MARKET_IMAGE -> stringResource(R.string.bazaar_ocr_issue_not_market)
    MarketIssueCode.TYPE_MISMATCH -> stringResource(R.string.bazaar_ocr_issue_type_mismatch)
    MarketIssueCode.NO_DATA -> stringResource(R.string.bazaar_ocr_issue_no_data)
    MarketIssueCode.EXPIRED -> stringResource(R.string.bazaar_ocr_issue_expired)
    MarketIssueCode.UID_INVALID -> stringResource(R.string.bazaar_ocr_issue_uid_invalid)
    MarketIssueCode.TRUNCATED -> stringResource(R.string.bazaar_ocr_issue_truncated)
    else -> stringResource(R.string.bazaar_ocr_issue_generic_fmt, code.wireName)
}
