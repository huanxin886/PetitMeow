package com.aliothmoon.maafw.ui.crop

import com.aliothmoon.maafw.ui.components.PetitHelpButton
import androidx.compose.foundation.BorderStroke
import androidx.compose.foundation.background
import androidx.compose.foundation.clickable
import androidx.compose.foundation.horizontalScroll
import androidx.compose.foundation.layout.Arrangement
import androidx.compose.foundation.layout.Box
import androidx.compose.foundation.layout.Column
import androidx.compose.foundation.layout.ExperimentalLayoutApi
import androidx.compose.foundation.layout.FlowRow
import androidx.compose.foundation.layout.Row
import androidx.compose.foundation.layout.Spacer
import androidx.compose.foundation.layout.fillMaxSize
import androidx.compose.foundation.layout.fillMaxWidth
import androidx.compose.foundation.layout.padding
import androidx.compose.foundation.layout.size
import androidx.compose.foundation.rememberScrollState
import androidx.compose.foundation.shape.RoundedCornerShape
import androidx.compose.foundation.verticalScroll
import androidx.compose.material.icons.Icons
import androidx.compose.material.icons.automirrored.filled.ArrowBack
import androidx.compose.material.icons.outlined.AutoAwesome
import androidx.compose.material.icons.outlined.Check
import androidx.compose.material.icons.outlined.Eco
import androidx.compose.material.icons.outlined.ExpandLess
import androidx.compose.material.icons.outlined.ExpandMore
import androidx.compose.material.icons.outlined.RestaurantMenu
import androidx.compose.material.icons.outlined.WarningAmber
import androidx.compose.material3.AlertDialog
import androidx.compose.material3.ExperimentalMaterial3Api
import androidx.compose.material3.HorizontalDivider
import androidx.compose.material3.Icon
import androidx.compose.material3.IconButton
import androidx.compose.material3.MaterialTheme
import androidx.compose.material3.PrimaryScrollableTabRow
import androidx.compose.material3.Scaffold
import androidx.compose.material3.SnackbarHost
import androidx.compose.material3.SnackbarHostState
import androidx.compose.material3.Surface
import androidx.compose.material3.Tab
import androidx.compose.material3.Text
import androidx.compose.material3.TextButton
import androidx.compose.material3.TopAppBar
import androidx.compose.runtime.Composable
import androidx.compose.runtime.LaunchedEffect
import androidx.compose.runtime.getValue
import androidx.compose.runtime.mutableStateOf
import androidx.compose.runtime.remember
import androidx.compose.runtime.saveable.rememberSaveable
import androidx.compose.runtime.setValue
import androidx.compose.ui.Alignment
import androidx.compose.ui.Modifier
import androidx.compose.ui.draw.clip
import androidx.compose.ui.platform.LocalConfiguration
import androidx.compose.ui.platform.LocalContext
import androidx.compose.ui.res.stringResource
import androidx.compose.ui.text.font.FontWeight
import androidx.compose.ui.text.style.TextOverflow
import androidx.compose.ui.unit.dp
import androidx.lifecycle.compose.collectAsStateWithLifecycle
import androidx.lifecycle.viewmodel.compose.viewModel
import com.aliothmoon.maafw.R
import com.aliothmoon.maafw.compost.CompostReminderGateway
import com.aliothmoon.maafw.compost.CompostTimerStore
import com.aliothmoon.maafw.crop.CropCatalog
import com.aliothmoon.maafw.crop.CropDef
import com.aliothmoon.maafw.crop.CropFruitTier
import com.aliothmoon.maafw.crop.CropProgressStore
import com.aliothmoon.maafw.flower.FlowerColorId
import com.aliothmoon.maafw.flower.FlowerFamilyId
import com.aliothmoon.maafw.living.DreamcrownGuide
import com.aliothmoon.maafw.stats.AccountProfileEntry
import com.aliothmoon.maafw.stats.AccountScopedStats
import com.aliothmoon.maafw.theme.MaaDesignTokens
import com.aliothmoon.maafw.theme.MaaTheme
import com.aliothmoon.maafw.theme.OpaqueTheme
import com.aliothmoon.maafw.ui.components.MaaButton
import com.aliothmoon.maafw.ui.components.MaaChoiceChip
import com.aliothmoon.maafw.ui.components.MaaOutlinedButton
import com.aliothmoon.maafw.ui.handbook.HandbookItemIcon
import com.aliothmoon.maafw.ui.handbook.HandbookProgressGroup
import com.aliothmoon.maafw.ui.handbook.HandbookProgressPill
import com.aliothmoon.maafw.ui.handbook.HandbookProgressSection
import com.aliothmoon.maafw.ui.handbook.HandbookProgressSheet
import java.util.Locale

/** 种植与配肥中心独立路由常量（供协调者无冲突接入导航图）。 */
object CropWorkbenchRoutes {
    const val CROP_WORKBENCH = "crop_workbench"
}

/**
 * 完整农作物图鉴与种植配肥中心（Material 3 / Jetpack Compose）。
 *
 * 含 5 个协同页签：
 * 1. **图鉴**：17 种农作物目录、拼音/中英/形态检索、网格/列表切换、轻点图标快标「已种植」与作物详情弹窗（含关联菜谱跳转）；
 * 2. **焕彩诱变**：5 档保底计数器、68 种焕彩果王诱变概率、交互式九宫格周围 1 格颜色植株模拟器、诱变花卉跳转与 4 套标准阵型图解；
 * 3. **进度与等级**：153 种果实收集明细（含全选/清空/撤销）与种植 Lv.1–12 成长路线表（按账号隔离哈希落盘）；
 * 4. **菜市行情**：12:00/20:00 刷价实时倒计时、自家/友邻溢价滑块、每日 200 上限单/多作物利润最大化分配与非当期 5 折亏损警告；
 * 5. **配肥中心**：直接复用既有 `FertilizerPlannerHost` 与 `CompostTimerStore`/`CompostTimerViewModel`，共享同一份配肥桶倒计时存储。
 */
@OptIn(ExperimentalMaterial3Api::class)
@Composable
fun CropWorkbenchScreen(
    onBack: () -> Unit,
    modifier: Modifier = Modifier,
    initialTab: CropWorkbenchTab = CropWorkbenchTab.HANDBOOK,
    initialCropSeedId: Int? = null,
    progressStore: CropProgressStore? = null,
    compostStore: CompostTimerStore? = null,
    compostNotifier: CompostReminderGateway? = null,
    onJumpToRecipe: ((recipeId: String) -> Unit)? = null,
    onJumpToFlower: ((family: FlowerFamilyId, color: FlowerColorId) -> Unit)? = null,
    viewModel: CropWorkbenchViewModel? = null,
    snackbarHostState: SnackbarHostState = remember { SnackbarHostState() },
) {
    val context = LocalContext.current
    val resolvedVm: CropWorkbenchViewModel = viewModel ?: viewModel(
        factory = remember(context, initialTab, initialCropSeedId, progressStore) {
            CropWorkbenchViewModel.defaultFactory(
                context = context,
                initialTab = initialTab,
                initialCropSeedId = initialCropSeedId,
                progressStore = progressStore,
            )
        },
    )
    val state by resolvedVm.uiState.collectAsStateWithLifecycle()
    val languageTag = currentCropLanguageTag()
    var progressSheetOpen by remember { mutableStateOf(false) }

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

    Scaffold(
        modifier = modifier.fillMaxSize(),
        containerColor = MaterialTheme.colorScheme.background,
        snackbarHost = { SnackbarHost(snackbarHostState) },
        topBar = {
            TopAppBar(
                title = {
                    Row(
                        verticalAlignment = Alignment.CenterVertically,
                        horizontalArrangement = Arrangement.spacedBy(8.dp),
                    ) {
                        Text(
                            text = stringResource(R.string.crop_hb_screen_title),
                            maxLines = 1,
                            overflow = TextOverflow.Ellipsis,
                        )
                        HandbookProgressPill(
                            label = stringResource(R.string.hb_exp_progress_pill_collected),
                            collected = state.progress.ownedCount,
                            total = CropCatalog.TOTAL_FRUIT_COUNT,
                            onClick = { progressSheetOpen = true },
                        )
                    }
                },
                navigationIcon = {
                    IconButton(onClick = onBack) {
                        Icon(
                            imageVector = Icons.AutoMirrored.Filled.ArrowBack,
                            contentDescription = stringResource(R.string.crop_hb_back),
                        )
                    }
                },
                actions = {
                    PetitHelpButton(workbenchId = "crops")
                },
            )
        },
    ) { innerPadding ->
        Column(
            modifier = Modifier
                .fillMaxSize()
                .padding(innerPadding),
        ) {
            if (state.accounts.size > 1) {
                CropAccountStrip(
                    accounts = state.accounts,
                    activeAccountKey = state.activeAccountKey,
                    onSelectAccount = resolvedVm::selectAccount,
                )
            }

            PrimaryScrollableTabRow(
                selectedTabIndex = state.activeTab.ordinal,
                edgePadding = 12.dp,
            ) {
                CropWorkbenchTab.entries.forEach { tab ->
                    Tab(
                        selected = state.activeTab == tab,
                        onClick = { resolvedVm.selectTab(tab) },
                        text = {
                            Text(
                                text = stringResource(tab.labelRes),
                                maxLines = 1,
                                overflow = TextOverflow.Ellipsis,
                            )
                        },
                    )
                }
            }

            if (state.storageBlocked) {
                Surface(
                    color = MaterialTheme.colorScheme.errorContainer,
                    modifier = Modifier.fillMaxWidth(),
                ) {
                    Row(
                        modifier = Modifier
                            .fillMaxWidth()
                            .padding(horizontal = 12.dp, vertical = 8.dp),
                        verticalAlignment = Alignment.CenterVertically,
                        horizontalArrangement = Arrangement.spacedBy(8.dp),
                    ) {
                        Icon(
                            imageVector = Icons.Outlined.WarningAmber,
                            contentDescription = null,
                            tint = MaterialTheme.colorScheme.onErrorContainer,
                            modifier = Modifier.size(18.dp),
                        )
                        Text(
                            text = stringResource(R.string.crop_hb_storage_blocked_banner),
                            style = MaterialTheme.typography.labelMedium,
                            color = MaterialTheme.colorScheme.onErrorContainer,
                            modifier = Modifier.weight(1f),
                        )
                        TextButton(onClick = resolvedVm::resetAndUnblockStorage) {
                            Text(
                                text = stringResource(R.string.crop_hb_storage_reset_btn),
                                color = MaterialTheme.colorScheme.onErrorContainer,
                            )
                        }
                    }
                }
            }

            when (state.activeTab) {
                CropWorkbenchTab.HANDBOOK -> CropHandbookTab(
                    state = state,
                    languageTag = languageTag,
                    onQueryChange = resolvedVm::updateQuery,
                    onSelectFilter = resolvedVm::selectProgressFilter,
                    onSelectLayout = resolvedVm::selectLayout,
                    onResetFilters = resolvedVm::resetHandbookFilters,
                    onTogglePlanted = { crop ->
                        crop.normalFruit?.id?.let(resolvedVm::toggleFruitOwned)
                    },
                    onOpenDetail = resolvedVm::openCropDetail,
                )

                CropWorkbenchTab.RADIANT -> CropRadiantTab(
                    state = state,
                    languageTag = languageTag,
                    onSelectCrop = resolvedVm::selectRadiantCrop,
                    onSelectMutant = resolvedVm::selectRadiantMutant,
                    onOpenDetail = resolvedVm::openCropDetail,
                    onPityChange = resolvedVm::setRadiantPityCount,
                    onSimulateInduce = resolvedVm::applyOptimalSurroundingForMutant,
                    onSelectBrush = resolvedVm::selectBrush,
                    onTapNineGridCell = resolvedVm::tapNineGridCell,
                    onAdjustSurrounding = resolvedVm::adjustSurroundingTag,
                    onResetSurrounding = resolvedVm::resetSurroundingTags,
                    onSelectFormation = resolvedVm::selectFormation,
                    onJumpToFlower = onJumpToFlower,
                )

                CropWorkbenchTab.PROGRESS -> CropProgressTab(
                    state = state,
                    languageTag = languageTag,
                    onSelectSubTab = resolvedVm::selectProgressSubTab,
                    onToggleFruit = resolvedVm::toggleFruitOwned,
                    onSetCropAllOwned = resolvedVm::setCropAllOwned,
                    onClearAll = resolvedVm::clearAllOwnedFruits,
                    onUndo = resolvedVm::undoLastClearOrBatch,
                    onSetLevel = resolvedVm::setPlantingLevel,
                )

                CropWorkbenchTab.MARKET -> CropMarketTab(
                    state = state,
                    marketNowMsFlow = resolvedVm.marketNowMs,
                    languageTag = languageTag,
                    onSetUseLocalTz = resolvedVm::setMarketUseLocalTz,
                    onSelectCrop = resolvedVm::selectMarketCrop,
                    onQuantityChange = resolvedVm::setMarketQuantity,
                    onDailyUsedChange = resolvedVm::setMarketDailyUsed,
                    onOwnPriceChange = resolvedVm::setMarketOwnPricePct,
                    onFriendPriceChange = resolvedVm::setMarketFriendPricePct,
                    onCurrentPeriodChange = resolvedVm::setMarketIsCurrentPeriod,
                    onUseKingUnitChange = resolvedVm::setMarketUseKingUnit,
                    onAddToBasket = resolvedVm::addCurrentToMarketBasket,
                    onRemoveBasketOffer = resolvedVm::removeMarketBasketOffer,
                    onClearBasket = resolvedVm::clearMarketBasket,
                )

                CropWorkbenchTab.FERTILIZER -> CropFertilizerTab(
                    plantingLevel = state.progress.plantingLevel,
                    compostStore = compostStore,
                    compostNotifier = compostNotifier,
                )
            }
        }
    }

    // 页头进度明细弹窗 (#1903)：按果实形态（普通/焕彩果王/梦幻果王/其他）与按 17 种农作物双视角批操作与原位撤销
    if (progressSheetOpen) {
        val allFruitIds = remember {
            CropCatalog.ALL_CROPS.flatMap { crop -> crop.fruits.map { it.id.toString() } }
        }
        val ownedIdStrings = remember(state.progress.ownedFruitIds) {
            state.progress.ownedFruitIds.mapTo(LinkedHashSet()) { it.toString() }
        }
        val normalIds = remember {
            CropCatalog.ALL_CROPS.flatMap { c -> c.fruits.filter { it.tier == CropFruitTier.NORMAL }.map { it.id.toString() } }
        }
        val radiantIds = remember {
            CropCatalog.ALL_CROPS.flatMap { c -> c.fruits.filter { it.isRadiant }.map { it.id.toString() } }
        }
        val dreamIds = remember {
            CropCatalog.ALL_CROPS.flatMap { c -> c.fruits.filter { it.tier == CropFruitTier.DREAM_KING }.map { it.id.toString() } }
        }
        val otherIds = remember {
            CropCatalog.ALL_CROPS.flatMap { c ->
                c.fruits.filter {
                    it.tier != CropFruitTier.NORMAL && !it.isRadiant && it.tier != CropFruitTier.DREAM_KING
                }.map { it.id.toString() }
            }
        }
        val typeGroups = listOf(
            HandbookProgressGroup("normal", "type", stringResource(R.string.hb_exp_progress_group_crop_normal), normalIds),
            HandbookProgressGroup("radiant", "type", stringResource(R.string.hb_exp_progress_group_crop_radiant), radiantIds),
            HandbookProgressGroup("dream", "type", stringResource(R.string.hb_exp_progress_group_crop_dream), dreamIds),
            HandbookProgressGroup("other", "type", stringResource(R.string.hb_exp_progress_group_crop_other), otherIds),
        ).filter { it.itemIds.isNotEmpty() }
        val cropGroups = CropCatalog.ALL_CROPS.map { crop ->
            HandbookProgressGroup(
                id = crop.seedId.toString(),
                sectionKey = "crop",
                title = crop.localizedName(languageTag),
                itemIds = crop.fruits.map { it.id.toString() },
            )
        }
        val sections = listOf(
            HandbookProgressSection("type", stringResource(R.string.hb_exp_progress_sec_by_fruit_type), typeGroups),
            HandbookProgressSection("crop", stringResource(R.string.hb_exp_progress_sec_by_crop), cropGroups),
        )
        HandbookProgressSheet(
            title = stringResource(R.string.hb_exp_progress_sheet_crop),
            allItemIds = allFruitIds,
            collectedIds = ownedIdStrings,
            sections = sections,
            undoState = state.progressUndoState,
            onApplyBatch = resolvedVm::applyProgressBatch,
            onUndoBatch = resolvedVm::undoProgressBatch,
            onDismiss = { progressSheetOpen = false },
        )
    }

    state.detailCrop?.let { crop ->
        CropDetailDialog(
            crop = crop,
            languageTag = languageTag,
            ownedFruitIds = state.progress.ownedFruitIds,
            cookingBundle = state.cookingBundle,
            onDismiss = { resolvedVm.openCropDetail(null) },
            onToggleFruit = resolvedVm::toggleFruitOwned,
            onOpenRadiant = { resolvedVm.openRadiantForCrop(crop.seedId) },
            onJumpToRecipe = onJumpToRecipe,
        )
    }
}

@Composable
internal fun currentCropLanguageTag(): String {
    val configuration = LocalConfiguration.current
    val locale = if (configuration.locales.isEmpty) Locale.getDefault() else configuration.locales[0]
    return locale.toLanguageTag()
}

@Composable
private fun CropAccountStrip(
    accounts: List<AccountProfileEntry>,
    activeAccountKey: String,
    onSelectAccount: (String) -> Unit,
) {
    Row(
        modifier = Modifier
            .fillMaxWidth()
            .horizontalScroll(rememberScrollState())
            .padding(horizontal = 12.dp, vertical = 6.dp),
        horizontalArrangement = Arrangement.spacedBy(6.dp),
        verticalAlignment = Alignment.CenterVertically,
    ) {
        val defaultSelected = activeAccountKey == AccountScopedStats.DEFAULT_ACCOUNT_KEY
        if (accounts.none { it.accountKey == AccountScopedStats.DEFAULT_ACCOUNT_KEY }) {
            MaaChoiceChip(
                label = stringResource(R.string.crop_hb_account_default),
                selected = defaultSelected,
                onClick = { onSelectAccount(AccountScopedStats.DEFAULT_ACCOUNT_KEY) },
            )
        }
        accounts.forEach { account ->
            val label = account.alias.trim().ifEmpty {
                stringResource(R.string.crop_hb_account_slot_fmt, account.slotNumber)
            }
            MaaChoiceChip(
                label = label,
                selected = account.accountKey == activeAccountKey,
                onClick = { onSelectAccount(account.accountKey) },
            )
        }
    }
}

@OptIn(ExperimentalLayoutApi::class)
@Composable
private fun CropDetailDialog(
    crop: CropDef,
    languageTag: String,
    ownedFruitIds: Set<Int>,
    cookingBundle: CropCookingLinkBundle,
    onDismiss: () -> Unit,
    onToggleFruit: (Int) -> Unit,
    onOpenRadiant: () -> Unit,
    onJumpToRecipe: ((recipeId: String) -> Unit)?,
) {
    val scheme = MaterialTheme.colorScheme
    val palette = MaaTheme.palette
    val normalFruit = crop.normalFruit
    val dreamFruit = crop.dreamKingFruit
    val planted = normalFruit != null && normalFruit.id in ownedFruitIds
    val dreamOwned = dreamFruit != null && dreamFruit.id in ownedFruitIds
    val ownedCount = crop.fruits.count { it.id in ownedFruitIds }
    val recipes = remember(crop.seedId, cookingBundle.recipes, cookingBundle.details) {
        CropCatalog.recipesForCrop(crop.seedId, cookingBundle.recipes, cookingBundle.details)
    }
    val guideNotes = remember(languageTag) { DreamcrownGuide.notes(languageTag) }
    var showGuideNotes by rememberSaveable(crop.seedId) { mutableStateOf(false) }
    var expandAllRecipes by rememberSaveable(crop.seedId) { mutableStateOf(false) }
    val visibleRecipes = if (expandAllRecipes) recipes else recipes.take(12)

    OpaqueTheme {
        AlertDialog(
            onDismissRequest = onDismiss,
            title = {
                Row(
                    verticalAlignment = Alignment.CenterVertically,
                    horizontalArrangement = Arrangement.spacedBy(10.dp),
                ) {
                    HandbookItemIcon(
                        itemName = crop.name,
                        size = 40.dp,
                        fallback = {
                            Icon(
                                imageVector = Icons.Outlined.Eco,
                                contentDescription = null,
                                tint = scheme.primary,
                                modifier = Modifier.size(28.dp),
                            )
                        },
                    )
                    Column(modifier = Modifier.weight(1f)) {
                        Text(
                            text = crop.localizedName(languageTag),
                            style = MaterialTheme.typography.titleMedium,
                            fontWeight = FontWeight.Bold,
                            maxLines = 1,
                            overflow = TextOverflow.Ellipsis,
                        )
                        Text(
                            text = if (crop.singleDay) {
                                stringResource(R.string.crop_hb_cycle_single_day)
                            } else {
                                stringResource(R.string.crop_hb_cycle_multi_day_fmt, crop.rounds)
                            },
                            style = MaterialTheme.typography.labelSmall,
                            color = scheme.onSurfaceVariant,
                        )
                    }
                }
            },
            text = {
                Column(
                    modifier = Modifier
                        .fillMaxWidth()
                        .verticalScroll(rememberScrollState()),
                    verticalArrangement = Arrangement.spacedBy(MaaDesignTokens.Spacing.md),
                ) {
                    // 快捷操作行：已种植 / 已获果王 / 跳转焕彩模拟器
                    FlowRow(
                        horizontalArrangement = Arrangement.spacedBy(6.dp),
                        verticalArrangement = Arrangement.spacedBy(6.dp),
                    ) {
                        if (normalFruit != null) {
                            MaaChoiceChip(
                                label = stringResource(
                                    if (planted) R.string.crop_hb_detail_planted
                                    else R.string.crop_hb_detail_mark_planted,
                                ),
                                selected = planted,
                                onClick = { onToggleFruit(normalFruit.id) },
                            )
                        }
                        if (dreamFruit != null) {
                            MaaChoiceChip(
                                label = stringResource(
                                    if (dreamOwned) R.string.crop_hb_detail_dream_owned
                                    else R.string.crop_hb_detail_mark_dream,
                                ),
                                selected = dreamOwned,
                                onClick = { onToggleFruit(dreamFruit.id) },
                            )
                        }
                        MaaOutlinedButton(onClick = onOpenRadiant) {
                            Icon(
                                imageVector = Icons.Outlined.AutoAwesome,
                                contentDescription = null,
                                modifier = Modifier.size(16.dp),
                            )
                            Spacer(Modifier.size(4.dp))
                            Text(text = stringResource(R.string.crop_hb_detail_to_radiant))
                        }
                    }

                    HorizontalDivider()

                    // 9 种果实形态收集勾选
                    Text(
                        text = stringResource(R.string.crop_hb_detail_forms_title_fmt, ownedCount, crop.fruits.size),
                        style = MaterialTheme.typography.titleSmall,
                        fontWeight = FontWeight.SemiBold,
                    )
                    FlowRow(
                        horizontalArrangement = Arrangement.spacedBy(6.dp),
                        verticalArrangement = Arrangement.spacedBy(6.dp),
                    ) {
                        crop.fruits.forEach { fruit ->
                            val checked = fruit.id in ownedFruitIds
                            Surface(
                                shape = RoundedCornerShape(10.dp),
                                color = when {
                                    checked -> palette.success.container.copy(alpha = 0.72f)
                                    fruit.isRadiant -> scheme.primaryContainer.copy(alpha = 0.35f)
                                    else -> scheme.surfaceVariant.copy(alpha = 0.45f)
                                },
                                border = BorderStroke(
                                    width = 1.dp,
                                    color = when {
                                        checked -> palette.success.content.copy(alpha = 0.6f)
                                        fruit.isRadiant -> scheme.primary.copy(alpha = 0.4f)
                                        else -> scheme.outlineVariant
                                    },
                                ),
                                modifier = Modifier
                                    .clip(RoundedCornerShape(10.dp))
                                    .clickable { onToggleFruit(fruit.id) },
                            ) {
                                Row(
                                    modifier = Modifier.padding(horizontal = 8.dp, vertical = 5.dp),
                                    verticalAlignment = Alignment.CenterVertically,
                                    horizontalArrangement = Arrangement.spacedBy(5.dp),
                                ) {
                                    if (checked) {
                                        Icon(
                                            imageVector = Icons.Outlined.Check,
                                            contentDescription = null,
                                            tint = palette.success.content,
                                            modifier = Modifier.size(13.dp),
                                        )
                                    }
                                    HandbookItemIcon(
                                        itemName = fruit.name,
                                        size = 20.dp,
                                        fallback = {
                                            Box(
                                                modifier = Modifier
                                                    .size(10.dp)
                                                    .clip(RoundedCornerShape(999.dp))
                                                    .background(
                                                        if (fruit.isRadiant) scheme.primary else scheme.outline,
                                                    ),
                                            )
                                        },
                                    )
                                    Text(
                                        text = "${fruit.localizedName(languageTag)} (${fruit.price})",
                                        style = MaterialTheme.typography.labelSmall,
                                        fontWeight = if (checked) FontWeight.SemiBold else FontWeight.Normal,
                                        color = scheme.onSurface,
                                    )
                                }
                            }
                        }
                    }

                    HorizontalDivider()

                    // 作物信息与解锁指标
                    Text(
                        text = stringResource(R.string.crop_hb_detail_info_title),
                        style = MaterialTheme.typography.titleSmall,
                        fontWeight = FontWeight.SemiBold,
                    )
                    Column(verticalArrangement = Arrangement.spacedBy(4.dp)) {
                        Text(
                            text = stringResource(
                                R.string.crop_hb_detail_seed_fmt,
                                crop.localizedSeedName(languageTag),
                            ),
                            style = MaterialTheme.typography.bodySmall,
                        )
                        Text(
                            text = crop.unlockLevel?.let {
                                stringResource(R.string.crop_hb_detail_unlock_lv_fmt, it)
                            } ?: stringResource(R.string.crop_hb_detail_unlock_special),
                            style = MaterialTheme.typography.bodySmall,
                            color = scheme.onSurfaceVariant,
                        )
                        Text(
                            text = stringResource(
                                R.string.crop_hb_detail_metrics_fmt,
                                crop.stages,
                                crop.rounds,
                                crop.basePrice,
                                crop.kingPrice,
                                crop.radiantPrice,
                                crop.materialPrice,
                            ),
                            style = MaterialTheme.typography.bodySmall.copy(fontFeatureSettings = "tnum"),
                            color = scheme.onSurfaceVariant,
                        )
                        Text(
                            text = if (crop.inCropMarket && crop.marketFactor != null) {
                                stringResource(
                                    R.string.crop_hb_detail_market_yes_fmt,
                                    String.format(Locale.US, "%.1f", crop.marketFactor),
                                )
                            } else {
                                stringResource(R.string.crop_hb_detail_market_no)
                            },
                            style = MaterialTheme.typography.bodySmall,
                            color = scheme.onSurfaceVariant,
                        )
                    }

                    HorizontalDivider()

                    // 梦幻果王三步法 + 实测 5 条细则折叠
                    Text(
                        text = stringResource(R.string.crop_hb_detail_dream_guide_title),
                        style = MaterialTheme.typography.titleSmall,
                        fontWeight = FontWeight.SemiBold,
                    )
                    Column(verticalArrangement = Arrangement.spacedBy(4.dp)) {
                        Text(
                            text = stringResource(R.string.crop_hb_detail_dream_step1),
                            style = MaterialTheme.typography.bodySmall,
                        )
                        Text(
                            text = stringResource(R.string.crop_hb_detail_dream_step2),
                            style = MaterialTheme.typography.bodySmall,
                        )
                        Text(
                            text = stringResource(R.string.crop_hb_detail_dream_step3_fmt, crop.kingPrice),
                            style = MaterialTheme.typography.bodySmall,
                            color = scheme.onSurfaceVariant,
                        )
                    }

                    Surface(
                        shape = RoundedCornerShape(10.dp),
                        color = scheme.surfaceVariant.copy(alpha = 0.45f),
                        modifier = Modifier
                            .fillMaxWidth()
                            .clip(RoundedCornerShape(10.dp))
                            .clickable { showGuideNotes = !showGuideNotes },
                    ) {
                        Column(
                            modifier = Modifier.padding(10.dp),
                            verticalArrangement = Arrangement.spacedBy(6.dp),
                        ) {
                            Row(
                                modifier = Modifier.fillMaxWidth(),
                                verticalAlignment = Alignment.CenterVertically,
                                horizontalArrangement = Arrangement.SpaceBetween,
                            ) {
                                Text(
                                    text = stringResource(R.string.crop_hb_detail_guide_notes_toggle),
                                    style = MaterialTheme.typography.labelMedium,
                                    fontWeight = FontWeight.SemiBold,
                                )
                                Icon(
                                    imageVector = if (showGuideNotes) Icons.Outlined.ExpandLess else Icons.Outlined.ExpandMore,
                                    contentDescription = null,
                                    modifier = Modifier.size(18.dp),
                                )
                            }
                            if (showGuideNotes) {
                                guideNotes.forEach { note ->
                                    Column(verticalArrangement = Arrangement.spacedBy(2.dp)) {
                                        Text(
                                            text = note.title,
                                            style = MaterialTheme.typography.labelSmall,
                                            fontWeight = FontWeight.Bold,
                                            color = scheme.primary,
                                        )
                                        Text(
                                            text = note.body,
                                            style = MaterialTheme.typography.bodySmall,
                                            color = scheme.onSurfaceVariant,
                                        )
                                    }
                                }
                            }
                        }
                    }

                    HorizontalDivider()

                    // 可制作的菜谱（支持跳转菜谱回调 + 已收集标识）
                    Row(
                        verticalAlignment = Alignment.CenterVertically,
                        horizontalArrangement = Arrangement.spacedBy(6.dp),
                    ) {
                        Icon(
                            imageVector = Icons.Outlined.RestaurantMenu,
                            contentDescription = null,
                            tint = scheme.primary,
                            modifier = Modifier.size(16.dp),
                        )
                        Text(
                            text = stringResource(R.string.crop_hb_detail_recipes_title_fmt, recipes.size),
                            style = MaterialTheme.typography.titleSmall,
                            fontWeight = FontWeight.SemiBold,
                        )
                    }
                    if (recipes.isEmpty()) {
                        Text(
                            text = stringResource(R.string.crop_hb_detail_recipes_empty),
                            style = MaterialTheme.typography.bodySmall,
                            color = scheme.onSurfaceVariant,
                        )
                    } else {
                        FlowRow(
                            horizontalArrangement = Arrangement.spacedBy(6.dp),
                            verticalArrangement = Arrangement.spacedBy(6.dp),
                        ) {
                            visibleRecipes.forEach { recipe ->
                                val isKnown = recipe.id in cookingBundle.collectedRecipeIds
                                val label = if (isKnown) "${recipe.name} ✓" else recipe.name
                                Surface(
                                    shape = RoundedCornerShape(10.dp),
                                    color = if (isKnown) {
                                        palette.success.container.copy(alpha = 0.55f)
                                    } else {
                                        scheme.secondaryContainer.copy(alpha = 0.55f)
                                    },
                                    border = BorderStroke(1.dp, scheme.outlineVariant),
                                    modifier = Modifier
                                        .clip(RoundedCornerShape(10.dp))
                                        .then(
                                            if (onJumpToRecipe != null) {
                                                Modifier.clickable {
                                                    onDismiss()
                                                    onJumpToRecipe(recipe.id)
                                                }
                                            } else {
                                                Modifier
                                            },
                                        ),
                                ) {
                                    Row(
                                        modifier = Modifier.padding(horizontal = 8.dp, vertical = 5.dp),
                                        verticalAlignment = Alignment.CenterVertically,
                                        horizontalArrangement = Arrangement.spacedBy(5.dp),
                                    ) {
                                        HandbookItemIcon(
                                            itemName = recipe.name,
                                            size = 18.dp,
                                            fallback = {
                                                Icon(
                                                    imageVector = Icons.Outlined.RestaurantMenu,
                                                    contentDescription = null,
                                                    tint = scheme.onSurfaceVariant,
                                                    modifier = Modifier.size(14.dp),
                                                )
                                            },
                                        )
                                        Text(
                                            text = label,
                                            style = MaterialTheme.typography.labelSmall,
                                            maxLines = 1,
                                            overflow = TextOverflow.Ellipsis,
                                        )
                                    }
                                }
                            }
                        }
                        if (recipes.size > 12) {
                            TextButton(onClick = { expandAllRecipes = !expandAllRecipes }) {
                                Text(
                                    text = if (expandAllRecipes) {
                                        stringResource(R.string.crop_hb_detail_recipes_collapse)
                                    } else {
                                        stringResource(R.string.crop_hb_detail_recipes_show_all_fmt, recipes.size)
                                    },
                                )
                            }
                        }
                    }
                }
            },
            confirmButton = {
                MaaButton(onClick = onDismiss) {
                    Text(text = stringResource(R.string.crop_hb_detail_close))
                }
            },
        )
    }
}
