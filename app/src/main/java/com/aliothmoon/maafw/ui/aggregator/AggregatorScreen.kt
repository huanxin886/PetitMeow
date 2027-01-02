package com.aliothmoon.maafw.ui.aggregator

import com.aliothmoon.maafw.ui.components.PetitHelpButton
import android.content.ClipData
import android.content.ClipboardManager
import android.content.Context
import android.graphics.BitmapFactory
import android.net.Uri
import android.widget.Toast
import androidx.activity.compose.rememberLauncherForActivityResult
import androidx.activity.result.contract.ActivityResultContracts
import androidx.annotation.StringRes
import androidx.compose.foundation.horizontalScroll
import androidx.compose.foundation.layout.Arrangement
import androidx.compose.foundation.layout.Box
import androidx.compose.foundation.layout.Column
import androidx.compose.foundation.layout.Row
import androidx.compose.foundation.layout.fillMaxSize
import androidx.compose.foundation.layout.fillMaxWidth
import androidx.compose.foundation.layout.padding
import androidx.compose.foundation.layout.size
import androidx.compose.foundation.rememberScrollState
import androidx.compose.foundation.shape.RoundedCornerShape
import androidx.compose.material.icons.Icons
import androidx.compose.material.icons.automirrored.outlined.TrendingUp
import androidx.compose.material.icons.outlined.Add
import androidx.compose.material.icons.outlined.ArrowDropDown
import androidx.compose.material.icons.outlined.DocumentScanner
import androidx.compose.material.icons.outlined.History
import androidx.compose.material.icons.outlined.Person
import androidx.compose.material.icons.outlined.Public
import androidx.compose.material.icons.outlined.ShoppingCart
import androidx.compose.material.icons.outlined.Storefront
import androidx.compose.material3.DropdownMenu
import androidx.compose.material3.DropdownMenuItem
import androidx.compose.material3.ExperimentalMaterial3Api
import androidx.compose.material3.ExtendedFloatingActionButton
import androidx.compose.material3.Icon
import androidx.compose.material3.IconButton
import androidx.compose.material3.MaterialTheme
import androidx.compose.material3.Scaffold
import androidx.compose.material3.SnackbarHost
import androidx.compose.material3.SnackbarHostState
import androidx.compose.material3.Surface
import androidx.compose.material3.Text
import androidx.compose.material3.TextButton
import androidx.compose.material3.TopAppBar
import androidx.compose.material3.TopAppBarDefaults
import androidx.compose.runtime.Composable
import androidx.compose.runtime.LaunchedEffect
import androidx.compose.runtime.getValue
import androidx.compose.runtime.mutableLongStateOf
import androidx.compose.runtime.mutableStateOf
import androidx.compose.runtime.remember
import androidx.compose.runtime.setValue
import androidx.compose.ui.Alignment
import androidx.compose.ui.Modifier
import androidx.compose.ui.platform.LocalContext
import androidx.compose.ui.res.stringResource
import androidx.compose.ui.text.font.FontWeight
import androidx.compose.ui.text.style.TextOverflow
import androidx.compose.ui.unit.dp
import androidx.lifecycle.compose.collectAsStateWithLifecycle
import androidx.lifecycle.viewmodel.compose.viewModel
import com.aliothmoon.maafw.R
import com.aliothmoon.maafw.aggregator.AggregatorChannel
import com.aliothmoon.maafw.aggregator.AggregatorListingItem
import com.aliothmoon.maafw.aggregator.AggregatorShopScanBridge
import com.aliothmoon.maafw.aggregator.AggregatorSource
import com.aliothmoon.maafw.aggregator.AggregatorSyncSource
import com.aliothmoon.maafw.bazaar.MarketChannel
import com.aliothmoon.maafw.capability.OfflineOcrEngine
import com.aliothmoon.maafw.constant.AppFiles
import com.aliothmoon.maafw.constant.AppPaths
import com.aliothmoon.maafw.stats.AccountProfileEntry
import com.aliothmoon.maafw.stats.AccountScopedStats
import com.aliothmoon.maafw.theme.MaaDesignTokens
import com.aliothmoon.maafw.theme.MaaIcons
import com.aliothmoon.maafw.theme.MaaTheme
import com.aliothmoon.maafw.ui.components.MaaChoiceChip
import com.aliothmoon.maafw.ui.components.MaaOutlinedButton
import com.aliothmoon.maafw.ui.components.MaaToneBadge
import java.io.File
import java.text.SimpleDateFormat
import java.util.Date
import java.util.Locale
import kotlinx.coroutines.delay

/** 聚合站五频道广场独立路由常量（供主壳 `Routes.kt` 与 `AppRootSubPages.kt` 挂接）。 */
object AggregatorRoutes {
    const val AGGREGATOR = "aggregator"
}

/**
 * 线上聚合站五频道广场与购物清单 / 菜价目标提醒二级页面（Material 3 / Jetpack Compose）。
 *
 * 完整支持：
 * 1. 顶栏区服映射切换（国服聚合站 / Gameta 亚美欧台）、手动刷新（冷却/缓存/过期提示）、
 *    我的发布、发布身份管理、分享图离线 OCR 导入及 [onLaunchShopItemScan]；
 * 2. 5 大频道切换（格连商店 / 今日菜价 / 特色花卉 / 寄卖 / 求购），格连商店支持拼音检索、多维属性与「只看未收集」筛选；
 * 3. 星码一键复制 + 一键拜访回调 [onVisitStarCode]（供主壳直调 `PetitVisitStarCode`）；
 * 4. 购物清单（含 `offersToday` 今日在售卖家反查）与菜价目标提醒（默认关闭、手动即查）。
 */
@OptIn(ExperimentalMaterial3Api::class)
@Composable
fun AggregatorScreen(
    onBack: () -> Unit,
    onVisitStarCode: (starCode: String) -> Unit,
    onLaunchShopItemScan: () -> Unit,
    modifier: Modifier = Modifier,
    initialGamePackage: String? = null,
    initialSource: AggregatorSource? = null,
    initialChannel: AggregatorChannel = AggregatorChannel.SHOP,
    onOpenNotificationSettings: (() -> Unit)? = null,
    ocrEngine: OfflineOcrEngine? = null,
    viewModel: AggregatorViewModel? = null,
    snackbarHostState: SnackbarHostState = remember { SnackbarHostState() },
) {
    val context = LocalContext.current
    val appContext = context.applicationContext
    val resolvedVm: AggregatorViewModel = viewModel ?: viewModel(
        factory = remember(context, initialGamePackage, initialSource, initialChannel) {
            AggregatorViewModel.defaultFactory(
                context = context,
                initialGamePackage = initialGamePackage,
                initialSource = initialSource,
                initialChannel = initialChannel,
            )
        },
    )
    val effectiveOcrEngine = remember(context, ocrEngine) {
        ocrEngine
            ?: OfflineOcrEngine.activeInstanceIfCreated()
            ?: OfflineOcrEngine(
                piRootProvider = {
                    runCatching { File(AppPaths.ROOT, AppFiles.PI_DIR) }
                        .getOrElse {
                            File(
                                appContext.getExternalFilesDir(null) ?: appContext.filesDir,
                                AppFiles.PI_DIR,
                            )
                        }
                },
                cacheDirProvider = { appContext.cacheDir },
            )
    }

    val state by resolvedVm.uiState.collectAsStateWithLifecycle()
    var sourceMenuExpanded by remember { mutableStateOf(false) }
    var pendingSoldOutItem by remember { mutableStateOf<AggregatorListingItem?>(null) }
    var nowMs by remember { mutableLongStateOf(System.currentTimeMillis()) }

    // 仅在处于冷却期时每秒推进倒计时，空闲零消耗
    LaunchedEffect(state.cooldownUntilMs) {
        while (state.cooldownUntilMs > System.currentTimeMillis()) {
            nowMs = System.currentTimeMillis()
            delay(1_000L)
        }
        nowMs = System.currentTimeMillis()
    }

    LaunchedEffect(state.notice?.token) {
        val notice = state.notice ?: return@LaunchedEffect
        val message = if (notice.formatArgs.isEmpty()) {
            context.getString(notice.messageRes)
        } else {
            context.getString(notice.messageRes, *notice.formatArgs.toTypedArray())
        }
        snackbarHostState.currentSnackbarData?.dismiss()
        snackbarHostState.showSnackbar(message)
        resolvedVm.clearNotice()
    }

    val ocrImagePicker = rememberLauncherForActivityResult(
        contract = ActivityResultContracts.GetContent(),
    ) { uri: Uri? ->
        if (uri == null) return@rememberLauncherForActivityResult
        resolvedVm.runShareImageOcr(
            copyImage = { copyShareImageToTempFile(appContext, uri) },
            imageReadErrorMessage = appContext.getString(R.string.agg_ocr_error_read),
            ocrEngine = effectiveOcrEngine,
        )
    }

    val copyStarCode: (String) -> Unit = { code ->
        val clean = code.trim()
        if (clean.isNotEmpty()) {
            copyTextToClipboard(context, "agg_star_code", clean)
            Toast.makeText(
                context,
                context.getString(R.string.agg_star_code_copied_fmt, clean),
                Toast.LENGTH_SHORT,
            ).show()
        }
    }
    val copyUid: (String) -> Unit = { uid ->
        val clean = uid.trim()
        if (clean.isNotEmpty()) {
            copyTextToClipboard(context, "agg_uid", clean)
            Toast.makeText(context, R.string.agg_uid_copied, Toast.LENGTH_SHORT).show()
        }
    }

    val cooldownSeconds = state.cooldownRemainingSeconds(nowMs)
    val pagePad = MaaTheme.style.layout.pageHorizontalPadding
    val isChannelTab = state.activeSection.toChannelOrNull() != null
    val canPublishCurrent = isChannelTab && state.source.isWritable && state.source.supportsChannel(state.activeChannel)

    Scaffold(
        modifier = modifier.fillMaxSize(),
        containerColor = MaterialTheme.colorScheme.background,
        snackbarHost = { SnackbarHost(snackbarHostState) },
        topBar = {
            TopAppBar(
                colors = TopAppBarDefaults.topAppBarColors(
                    containerColor = MaterialTheme.colorScheme.background,
                    titleContentColor = MaterialTheme.colorScheme.onBackground,
                ),
                navigationIcon = {
                    IconButton(onClick = onBack) {
                        Icon(
                            imageVector = MaaIcons.ArrowBack,
                            contentDescription = stringResource(R.string.agg_action_back),
                        )
                    }
                },
                title = {
                    Row(
                        verticalAlignment = Alignment.CenterVertically,
                        horizontalArrangement = Arrangement.spacedBy(MaaDesignTokens.Spacing.xs),
                    ) {
                        Text(
                            text = stringResource(R.string.agg_screen_title),
                            maxLines = 1,
                            overflow = TextOverflow.Ellipsis,
                        )
                        Box {
                            Surface(
                                shape = RoundedCornerShape(999.dp),
                                color = MaterialTheme.colorScheme.secondaryContainer,
                                onClick = { sourceMenuExpanded = true },
                            ) {
                                Row(
                                    modifier = Modifier.padding(horizontal = 8.dp, vertical = 4.dp),
                                    verticalAlignment = Alignment.CenterVertically,
                                    horizontalArrangement = Arrangement.spacedBy(2.dp),
                                ) {
                                    Icon(
                                        imageVector = Icons.Outlined.Public,
                                        contentDescription = null,
                                        modifier = Modifier.size(14.dp),
                                        tint = MaterialTheme.colorScheme.onSecondaryContainer,
                                    )
                                    Text(
                                        text = stringResource(sourceLabelRes(state.source)),
                                        style = MaterialTheme.typography.labelSmall,
                                        color = MaterialTheme.colorScheme.onSecondaryContainer,
                                        maxLines = 1,
                                    )
                                    Icon(
                                        imageVector = Icons.Outlined.ArrowDropDown,
                                        contentDescription = stringResource(R.string.agg_source_switch_title),
                                        modifier = Modifier.size(16.dp),
                                        tint = MaterialTheme.colorScheme.onSecondaryContainer,
                                    )
                                }
                            }
                            DropdownMenu(
                                expanded = sourceMenuExpanded,
                                onDismissRequest = { sourceMenuExpanded = false },
                            ) {
                                AggregatorSource.entries.forEach { src ->
                                    DropdownMenuItem(
                                        text = {
                                            Text(
                                                text = stringResource(sourceLabelRes(src)),
                                                fontWeight = if (src == state.source) FontWeight.Bold else FontWeight.Normal,
                                            )
                                        },
                                        onClick = {
                                            sourceMenuExpanded = false
                                            resolvedVm.switchSource(src)
                                        },
                                    )
                                }
                            }
                        }
                    }
                },
                actions = {
                    IconButton(onClick = { resolvedVm.openOcrImportDialog() }) {
                        Icon(
                            imageVector = Icons.Outlined.DocumentScanner,
                            contentDescription = stringResource(R.string.agg_action_ocr_import),
                        )
                    }
                    IconButton(onClick = onLaunchShopItemScan) {
                        Icon(
                            imageVector = Icons.Outlined.Storefront,
                            contentDescription = stringResource(R.string.agg_action_scan_shop),
                        )
                    }
                    if (state.source.isWritable) {
                        IconButton(onClick = resolvedVm::openMyPostsDialog) {
                            Icon(
                                imageVector = Icons.Outlined.History,
                                contentDescription = stringResource(R.string.agg_action_my_posts),
                            )
                        }
                        IconButton(onClick = resolvedVm::openIdentityDialog) {
                            Icon(
                                imageVector = Icons.Outlined.Person,
                                contentDescription = stringResource(R.string.agg_action_identity),
                            )
                        }
                    }
                    if (isChannelTab) {
                        IconButton(
                            onClick = { resolvedVm.refreshFeed(forceRefresh = true) },
                            enabled = !state.loading && cooldownSeconds == 0,
                        ) {
                            Icon(
                                imageVector = MaaIcons.Refresh,
                                contentDescription = stringResource(R.string.agg_action_refresh),
                            )
                        }
                    }
                    PetitHelpButton(workbenchId = "aggregator")
                },
            )
        },
        floatingActionButton = {
            if (canPublishCurrent) {
                ExtendedFloatingActionButton(
                    onClick = { resolvedVm.openPublishDialog(state.activeChannel) },
                    icon = { Icon(Icons.Outlined.Add, contentDescription = null) },
                    text = { Text(text = stringResource(R.string.agg_action_publish)) },
                )
            }
        },
    ) { innerPadding ->
        Column(
            modifier = Modifier
                .fillMaxSize()
                .padding(innerPadding),
        ) {
            // 顶部 5 频道 + 2 工具面板横滑切换条
            AggregatorSectionStrip(
                state = state,
                pagePad = pagePad,
                onSelectSection = resolvedVm::selectSection,
            )

            // 扫描草稿提醒条（仅展示预览入口，绝不自动静默发布）
            state.pendingScanResult?.let { scan ->
                val publishableCount = AggregatorShopScanBridge.publishableItemCount(scan)
                if (publishableCount > 0) {
                    Surface(
                        color = MaterialTheme.colorScheme.primaryContainer,
                        modifier = Modifier
                            .fillMaxWidth()
                            .padding(horizontal = pagePad, vertical = 4.dp),
                        shape = RoundedCornerShape(MaaTheme.style.radii.inner),
                    ) {
                        Row(
                            modifier = Modifier
                                .fillMaxWidth()
                                .padding(horizontal = 12.dp, vertical = 8.dp),
                            verticalAlignment = Alignment.CenterVertically,
                            horizontalArrangement = Arrangement.spacedBy(8.dp),
                        ) {
                            Text(
                                text = stringResource(R.string.agg_banner_scan_draft_fmt, publishableCount),
                                style = MaterialTheme.typography.bodySmall,
                                color = MaterialTheme.colorScheme.onPrimaryContainer,
                                modifier = Modifier.weight(1f),
                            )
                            TextButton(onClick = resolvedVm::dismissPendingShopScanDraft) {
                                Text(text = stringResource(R.string.agg_banner_scan_draft_dismiss))
                            }
                            MaaOutlinedButton(onClick = resolvedVm::reviewPendingShopScanDraft) {
                                Text(text = stringResource(R.string.agg_banner_scan_draft_review))
                            }
                        }
                    }
                }
            }

            // 国际服只读提示 / 缓存与冷却提示条
            if (isChannelTab) {
                AggregatorFeedStatusStrip(
                    state = state,
                    cooldownSeconds = cooldownSeconds,
                    pagePad = pagePad,
                    onRetry = { resolvedVm.refreshFeed(forceRefresh = true) },
                )
            } else if (state.accounts.size > 1) {
                AggregatorAccountStrip(
                    activeAccountKey = state.activeAccountKey,
                    accounts = state.accounts,
                    pagePad = pagePad,
                    onSelectAccount = resolvedVm::selectAccount,
                )
            }

            // 主内容区
            when (state.activeSection) {
                AggregatorTopSection.SHOPPING_LIST -> AggregatorShoppingListTab(
                    state = state.shoppingList,
                    pagePad = pagePad,
                    itemUsesVisitAllowance = resolvedVm::itemUsesVisitAllowance,
                    onQueryChange = resolvedVm::updateShoppingAddQuery,
                    onAddItem = { name -> resolvedVm.addItemToShoppingList(name, delta = 1) },
                    onSetQuantity = { item, qty ->
                        resolvedVm.setShoppingItemQuantity(
                            itemName = item.itemName,
                            quantity = qty,
                            catalogCategory = item.catalogCategory,
                            catalogQuality = item.catalogQuality,
                        )
                    },
                    onClearAll = resolvedVm::clearShoppingList,
                    onToggleRoute = resolvedVm::toggleShoppingRoute,
                    onCheckOffersToday = resolvedVm::checkShoppingOffersToday,
                    onSetQuotaLeft = resolvedVm::setShopPurchaseQuotaLeft,
                    onBuyStop = resolvedVm::buyShoppingStop,
                    onSkipStop = resolvedVm::skipShoppingStop,
                    onRestoreSkipped = resolvedVm::restoreSkippedShoppingStops,
                    onUndoLastStop = resolvedVm::undoLastShoppingStop,
                    onCopyStarCode = copyStarCode,
                    onVisitStarCode = onVisitStarCode,
                    onJumpToShop = { resolvedVm.selectSection(AggregatorTopSection.SHOP) },
                )

                AggregatorTopSection.PRICE_ALERTS -> AggregatorPriceAlertsTab(
                    state = state.priceAlerts,
                    pagePad = pagePad,
                    onToggleMaster = resolvedVm::setPriceAlertsMasterEnabled,
                    onUpsertRule = { crop, target, enabled ->
                        resolvedVm.upsertPriceAlertRule(crop, target, enabled, notifyToast = false)
                    },
                    onRemoveRule = resolvedVm::removePriceAlertRule,
                    onCheckNow = resolvedVm::checkPriceAlertsNow,
                    onOpenNotificationSettings = onOpenNotificationSettings,
                    onCopyStarCode = copyStarCode,
                    onVisitStarCode = onVisitStarCode,
                )

                else -> AggregatorChannelContent(
                    state = state,
                    pagePad = pagePad,
                    shopItemCollectionState = resolvedVm::shopItemCollectionState,
                    onSearchChange = resolvedVm::updateSearchQuery,
                    onSubmitSearch = resolvedVm::submitServerSearch,
                    onToggleShopTag = resolvedVm::toggleShopFilterTag,
                    onClearShopGroup = resolvedVm::clearShopFilterGroup,
                    onToggleShopDrawer = resolvedVm::toggleShopFilterDrawer,
                    onToggleShopUncollected = resolvedVm::toggleShopUncollectedOnly,
                    onSelectCropFilter = resolvedVm::selectCropFilter,
                    onSelectVegetableSort = resolvedVm::selectVegetableSort,
                    onSelectFlowerFilter = resolvedVm::selectFlowerFilter,
                    onToggleTradeOpenOnly = resolvedVm::toggleTradeOpenOnly,
                    onResetFilters = resolvedVm::resetChannelFilters,
                    onRefresh = { resolvedVm.refreshFeed(forceRefresh = true) },
                    onLoadMore = resolvedVm::loadMoreFeedPage,
                    onCopyStarCode = copyStarCode,
                    onCopyUid = copyUid,
                    onVisitStarCode = onVisitStarCode,
                    onLikeItem = resolvedVm::toggleLike,
                    onOpenShopSellers = resolvedVm::openShopSellers,
                    onAddToShoppingList = { item ->
                        resolvedVm.addItemToShoppingList(
                            itemName = item.itemName.ifBlank { item.title },
                            delta = 1,
                            catalogCategory = item.catalogCategory,
                            catalogQuality = item.catalogQuality,
                        )
                    },
                    onQuickAddPriceAlert = { crop, price ->
                        resolvedVm.upsertPriceAlertRule(crop, price, ruleEnabled = true, notifyToast = true)
                    },
                    onRequestSoldOut = { item -> pendingSoldOutItem = item },
                )
            }
        }
    }

    // 弹窗集合：发布 / 我的发布 / 发布身份 / 离线 OCR 导入 / 卖家列表 / 售罄确认
    if (state.publishState.open) {
        AggregatorPublishDialog(
            state = state.publishState,
            identities = state.identitiesState,
            onUpdate = resolvedVm::updatePublishState,
            onClearDraft = resolvedVm::clearPublishDraft,
            onLaunchShopScan = {
                resolvedVm.dismissPublishDialog()
                onLaunchShopItemScan()
            },
            onOpenOcrImport = {
                val targetOcrChannel = if (state.publishState.channel == AggregatorChannel.VEGETABLE_PRICE) {
                    MarketChannel.VEGETABLE_PRICE
                } else {
                    MarketChannel.SHOP
                }
                resolvedVm.openOcrImportDialog(targetOcrChannel)
            },
            onSubmit = resolvedVm::submitPublish,
            onDismiss = resolvedVm::dismissPublishDialog,
        )
    }

    if (state.myPostsState.open) {
        AggregatorMyPostsDialog(
            state = state.myPostsState,
            onRefresh = resolvedVm::refreshMyPosts,
            onDelist = resolvedVm::delistMyPost,
            onDismiss = resolvedVm::dismissMyPostsDialog,
        )
    }

    if (state.identityDialogOpen) {
        AggregatorIdentityDialog(
            identitiesState = state.identitiesState,
            onSaveProfile = resolvedVm::saveIdentityProfile,
            onRemoveProfile = resolvedVm::removeIdentityProfile,
            onSetDefault = resolvedVm::setDefaultIdentityProfile,
            onDismiss = resolvedVm::dismissIdentityDialog,
        )
    }

    if (state.ocrDialogOpen) {
        AggregatorOcrImportDialog(
            state = state.ocrState,
            onSelectChannel = resolvedVm::selectOcrChannel,
            onPickImage = { ocrImagePicker.launch("image/*") },
            onClear = resolvedVm::clearOcrImport,
            onApplyToDraft = resolvedVm::applyOcrResultToPublishDraft,
            onDismiss = resolvedVm::dismissOcrImportDialog,
        )
    }

    state.sellersDialog?.let { sellers ->
        AggregatorShopSellersDialog(
            state = sellers,
            writable = state.source.isWritable,
            likedKeys = state.likedKeys,
            busyActionKeys = state.busyActionKeys,
            onCopyStarCode = copyStarCode,
            onVisitStarCode = onVisitStarCode,
            onLike = resolvedVm::toggleLike,
            onLoadMore = resolvedVm::loadMoreShopSellers,
            onDismiss = resolvedVm::dismissShopSellers,
        )
    }

    pendingSoldOutItem?.let { item ->
        AggregatorConfirmDialog(
            title = stringResource(R.string.agg_consignment_mark_sold_out),
            message = stringResource(
                R.string.agg_consignment_sold_out_confirm_fmt,
                item.itemName.ifBlank { item.title.ifBlank { item.id } },
            ),
            onConfirm = {
                resolvedVm.markConsignmentSoldOut(item)
                pendingSoldOutItem = null
            },
            onDismiss = { pendingSoldOutItem = null },
        )
    }
}

@Composable
private fun AggregatorSectionStrip(
    state: AggregatorUiState,
    pagePad: androidx.compose.ui.unit.Dp,
    onSelectSection: (AggregatorTopSection) -> Unit,
) {
    val shoppingCount = state.shoppingList.state.items.sumOf { it.quantity.coerceAtLeast(0) }
    val activeAlertRules = state.priceAlerts.state.rules.count { it.enabled }

    Row(
        modifier = Modifier
            .fillMaxWidth()
            .horizontalScroll(rememberScrollState())
            .padding(horizontal = pagePad, vertical = MaaDesignTokens.Spacing.xs),
        horizontalArrangement = Arrangement.spacedBy(MaaDesignTokens.Spacing.xs),
        verticalAlignment = Alignment.CenterVertically,
    ) {
        AggregatorChannel.entries.forEach { channel ->
            val section = AggregatorTopSection.fromChannel(channel)
            val supported = state.source.supportsChannel(channel)
            MaaChoiceChip(
                label = stringResource(channelLabelRes(channel)),
                selected = state.activeSection == section,
                enabled = supported || state.activeSection == section,
                onClick = { onSelectSection(section) },
            )
        }
        MaaChoiceChip(
            label = if (shoppingCount > 0) {
                stringResource(R.string.agg_tab_shopping_list_fmt, shoppingCount)
            } else {
                stringResource(R.string.agg_tab_shopping_list)
            },
            selected = state.activeSection == AggregatorTopSection.SHOPPING_LIST,
            leading = {
                Icon(
                    imageVector = Icons.Outlined.ShoppingCart,
                    contentDescription = null,
                    modifier = Modifier.size(14.dp),
                )
            },
            onClick = { onSelectSection(AggregatorTopSection.SHOPPING_LIST) },
        )
        MaaChoiceChip(
            label = if (activeAlertRules > 0) {
                stringResource(R.string.agg_tab_price_alerts_fmt, activeAlertRules)
            } else {
                stringResource(R.string.agg_tab_price_alerts)
            },
            selected = state.activeSection == AggregatorTopSection.PRICE_ALERTS,
            leading = {
                Icon(
                    imageVector = Icons.AutoMirrored.Outlined.TrendingUp,
                    contentDescription = null,
                    modifier = Modifier.size(14.dp),
                )
            },
            onClick = { onSelectSection(AggregatorTopSection.PRICE_ALERTS) },
        )
    }
}

@Composable
private fun AggregatorFeedStatusStrip(
    state: AggregatorUiState,
    cooldownSeconds: Int,
    pagePad: androidx.compose.ui.unit.Dp,
    onRetry: () -> Unit,
) {
    val palette = MaaTheme.palette
    val hasStatusInfo = !state.source.isWritable ||
        state.stale ||
        state.fromCache ||
        cooldownSeconds > 0 ||
        state.feedError != null ||
        state.nextResetAtMs != null

    if (!hasStatusInfo) return

    Column(
        modifier = Modifier
            .fillMaxWidth()
            .padding(horizontal = pagePad, vertical = 2.dp),
        verticalArrangement = Arrangement.spacedBy(4.dp),
    ) {
        if (!state.source.isWritable) {
            Surface(
                color = MaterialTheme.colorScheme.surfaceVariant.copy(alpha = 0.6f),
                shape = RoundedCornerShape(MaaTheme.style.radii.inner),
                modifier = Modifier.fillMaxWidth(),
            ) {
                Text(
                    text = stringResource(R.string.agg_source_readonly_hint),
                    style = MaterialTheme.typography.labelSmall,
                    color = MaterialTheme.colorScheme.onSurfaceVariant,
                    modifier = Modifier.padding(horizontal = 10.dp, vertical = 6.dp),
                )
            }
        }

        if (state.stale) {
            Surface(
                color = MaterialTheme.colorScheme.tertiaryContainer,
                shape = RoundedCornerShape(MaaTheme.style.radii.inner),
                modifier = Modifier.fillMaxWidth(),
            ) {
                Row(
                    modifier = Modifier
                        .fillMaxWidth()
                        .padding(horizontal = 10.dp, vertical = 6.dp),
                    verticalAlignment = Alignment.CenterVertically,
                    horizontalArrangement = Arrangement.SpaceBetween,
                ) {
                    Text(
                        text = stringResource(
                            R.string.agg_banner_stale_fmt,
                            state.degradedReason?.takeIf { it.isNotBlank() } ?: formatClockTime(state.fetchedAtMs),
                        ),
                        style = MaterialTheme.typography.labelSmall,
                        color = MaterialTheme.colorScheme.onTertiaryContainer,
                        modifier = Modifier.weight(1f),
                    )
                    TextButton(onClick = onRetry, enabled = cooldownSeconds == 0 && !state.loading) {
                        Text(text = stringResource(R.string.agg_retry))
                    }
                }
            }
        } else if (state.feedError != null) {
            Surface(
                color = MaterialTheme.colorScheme.errorContainer,
                shape = RoundedCornerShape(MaaTheme.style.radii.inner),
                modifier = Modifier.fillMaxWidth(),
            ) {
                Row(
                    modifier = Modifier
                        .fillMaxWidth()
                        .padding(horizontal = 10.dp, vertical = 6.dp),
                    verticalAlignment = Alignment.CenterVertically,
                    horizontalArrangement = Arrangement.SpaceBetween,
                ) {
                    Text(
                        text = stringResource(
                            R.string.agg_error_load_fmt,
                            state.feedError.message.ifBlank { state.feedError.code.name },
                        ),
                        style = MaterialTheme.typography.labelSmall,
                        color = MaterialTheme.colorScheme.onErrorContainer,
                        modifier = Modifier.weight(1f),
                    )
                    TextButton(onClick = onRetry, enabled = cooldownSeconds == 0 && !state.loading) {
                        Text(text = stringResource(R.string.agg_retry))
                    }
                }
            }
        }

        if (state.syncSource != null || cooldownSeconds > 0 || state.nextResetAtMs != null) {
            Row(
                modifier = Modifier
                    .fillMaxWidth()
                    .horizontalScroll(rememberScrollState()),
                horizontalArrangement = Arrangement.spacedBy(6.dp),
                verticalAlignment = Alignment.CenterVertically,
            ) {
                state.syncSource?.let { sync ->
                    val label = if (state.fromCache && state.fetchedAtMs > 0L) {
                        stringResource(R.string.agg_banner_cache_fmt, formatClockTime(state.fetchedAtMs))
                    } else {
                        stringResource(syncSourceLabelRes(sync))
                    }
                    MaaToneBadge(
                        text = label,
                        tone = when (sync) {
                            AggregatorSyncSource.STALE_FALLBACK -> palette.warning
                            AggregatorSyncSource.NETWORK_FRESH, AggregatorSyncSource.NETWORK_304 -> palette.success
                            AggregatorSyncSource.MEMORY_CACHE, AggregatorSyncSource.DISK_CACHE -> palette.info
                        },
                    )
                }
                if (cooldownSeconds > 0) {
                    MaaToneBadge(
                        text = stringResource(R.string.agg_action_refresh_cooldown_fmt, cooldownSeconds),
                        tone = palette.neutral,
                    )
                }
                state.nextResetAtMs?.let { resetMs ->
                    MaaToneBadge(
                        text = stringResource(R.string.agg_banner_reset_fmt, formatClockTime(resetMs)),
                        tone = palette.neutral,
                    )
                }
            }
        }
    }
}

@Composable
private fun AggregatorAccountStrip(
    activeAccountKey: String,
    accounts: List<AccountProfileEntry>,
    pagePad: androidx.compose.ui.unit.Dp,
    onSelectAccount: (String) -> Unit,
) {
    Row(
        modifier = Modifier
            .fillMaxWidth()
            .horizontalScroll(rememberScrollState())
            .padding(horizontal = pagePad, vertical = 4.dp),
        horizontalArrangement = Arrangement.spacedBy(6.dp),
        verticalAlignment = Alignment.CenterVertically,
    ) {
        MaaChoiceChip(
            label = stringResource(R.string.agg_account_default),
            selected = activeAccountKey == AccountScopedStats.DEFAULT_ACCOUNT_KEY,
            onClick = { onSelectAccount(AccountScopedStats.DEFAULT_ACCOUNT_KEY) },
        )
        accounts.forEach { entry ->
            val label = entry.alias.ifBlank {
                stringResource(R.string.agg_account_slot_fmt, entry.slotNumber)
            }
            MaaChoiceChip(
                label = label,
                selected = activeAccountKey == entry.accountKey,
                onClick = { onSelectAccount(entry.accountKey) },
            )
        }
    }
}

@StringRes
internal fun sourceLabelRes(source: AggregatorSource): Int = when (source) {
    AggregatorSource.CN -> R.string.agg_source_cn
    AggregatorSource.GAMETA_ASIA -> R.string.agg_source_gameta_asia
    AggregatorSource.GAMETA_US -> R.string.agg_source_gameta_us
    AggregatorSource.GAMETA_EU -> R.string.agg_source_gameta_eu
    AggregatorSource.GAMETA_CHT -> R.string.agg_source_gameta_cht
}

@StringRes
internal fun channelLabelRes(channel: AggregatorChannel): Int = when (channel) {
    AggregatorChannel.SHOP -> R.string.agg_channel_shop
    AggregatorChannel.VEGETABLE_PRICE -> R.string.agg_channel_vegetable
    AggregatorChannel.FEATURED_FLOWER -> R.string.agg_channel_flower
    AggregatorChannel.CONSIGNMENT -> R.string.agg_channel_consignment
    AggregatorChannel.WANTED -> R.string.agg_channel_wanted
}

@StringRes
private fun syncSourceLabelRes(syncSource: AggregatorSyncSource): Int = when (syncSource) {
    AggregatorSyncSource.MEMORY_CACHE -> R.string.agg_sync_memory_cache
    AggregatorSyncSource.DISK_CACHE -> R.string.agg_sync_disk_cache
    AggregatorSyncSource.NETWORK_FRESH -> R.string.agg_sync_network_fresh
    AggregatorSyncSource.NETWORK_304 -> R.string.agg_sync_network_304
    AggregatorSyncSource.STALE_FALLBACK -> R.string.agg_sync_stale_fallback
}

internal fun formatClockTime(epochMs: Long): String {
    if (epochMs <= 0L) return "--:--"
    return SimpleDateFormat("HH:mm", Locale.US).format(Date(epochMs))
}

private fun copyTextToClipboard(context: Context, label: String, text: String) {
    val cm = context.getSystemService(Context.CLIPBOARD_SERVICE) as? ClipboardManager ?: return
    cm.setPrimaryClip(ClipData.newPlainText(label, text))
}

private const val AGG_MAX_SHARE_IMAGE_BYTES = 16L * 1024L * 1024L
private const val AGG_ORPHAN_IMAGE_TTL_MS = 60L * 60L * 1000L

private fun cleanupOrphanShareTempFiles(tmpDir: File, nowMs: Long = System.currentTimeMillis()) {
    val files = tmpDir.listFiles() ?: return
    for (file in files) {
        if (!file.isFile) continue
        if (!file.name.startsWith("agg_share_") || !file.name.endsWith(".img")) continue
        if (nowMs - file.lastModified() > AGG_ORPHAN_IMAGE_TTL_MS) {
            runCatching { file.delete() }
        }
    }
}

/** 安全拷贝 SAF 分享图到私有缓存临时文件并仅解码边界宽度（零像素内存占用）。 */
private fun copyShareImageToTempFile(context: Context, uri: Uri): Pair<File, Int>? {
    val tmpDir = File(context.applicationContext.cacheDir, "agg-ocr-tmp").apply { mkdirs() }
    cleanupOrphanShareTempFiles(tmpDir)
    val tmpFile = File(tmpDir, "agg_share_${System.nanoTime()}.img")
    var copiedOk = false
    try {
        context.contentResolver.openInputStream(uri)?.use { input ->
            tmpFile.outputStream().use { out ->
                val buf = ByteArray(16 * 1024)
                var total = 0L
                while (true) {
                    val read = input.read(buf)
                    if (read < 0) break
                    total += read
                    if (total > AGG_MAX_SHARE_IMAGE_BYTES) return null
                    out.write(buf, 0, read)
                }
                if (total <= 0L) return null
            }
        } ?: return null
        val opts = BitmapFactory.Options().apply { inJustDecodeBounds = true }
        BitmapFactory.decodeFile(tmpFile.absolutePath, opts)
        if (opts.outWidth <= 0 || opts.outHeight <= 0) return null
        copiedOk = true
        return tmpFile to opts.outWidth
    } finally {
        if (!copiedOk) {
            runCatching { tmpFile.delete() }
        }
    }
}
