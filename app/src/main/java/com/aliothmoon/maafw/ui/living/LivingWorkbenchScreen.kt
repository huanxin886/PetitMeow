package com.aliothmoon.maafw.ui.living

import com.aliothmoon.maafw.ui.components.PetitHelpButton
import androidx.compose.foundation.layout.Arrangement
import androidx.compose.foundation.layout.Box
import androidx.compose.foundation.layout.Column
import androidx.compose.foundation.layout.Row
import androidx.compose.foundation.layout.fillMaxSize
import androidx.compose.foundation.layout.fillMaxWidth
import androidx.compose.foundation.layout.padding
import androidx.compose.foundation.shape.RoundedCornerShape
import androidx.compose.material.icons.Icons
import androidx.compose.material.icons.automirrored.filled.ArrowBack
import androidx.compose.material3.CircularProgressIndicator
import androidx.compose.material3.ExperimentalMaterial3Api
import androidx.compose.material3.Icon
import androidx.compose.material3.IconButton
import androidx.compose.material3.MaterialTheme
import androidx.compose.material3.PrimaryTabRow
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
import com.aliothmoon.maafw.living.LivingCatalogId
import com.aliothmoon.maafw.ui.handbook.HandbookProgressGroup
import com.aliothmoon.maafw.ui.handbook.HandbookProgressPill
import com.aliothmoon.maafw.ui.handbook.HandbookProgressSection
import com.aliothmoon.maafw.ui.handbook.HandbookProgressSheet

/**
 * 生活与制造总工作台二级页面（Material 3 / Jetpack Compose）。
 *
 * 含 4 个核心页签：
 * 1. **图鉴**：家具（1055 件）/ 服饰（776 件）切换、全局拼音检索、分类/套组/获取途径分组（含凉草/裁荷 3 档创想礼盒）筛选、收集状态对照与一键加入愿望单；
 * 2. **愿望单**：按账号展示心愿清单、按来源与币种合计、一键将可制作家具批量导入制造队列；
 * 3. **背包库存**：6 页签背包库存与 104 种手工材料库存（手动微调、拼音搜索、缺失高亮、触发 [onLaunchBackpackScan]）；
 * 4. **制造队列**：单件/整队列收益排行与试算、队列增删改（1–99）/排序、材料缺口汇总、设备预设与触发 [onLaunchCraftQueue]（输出标准 `PetitCraftQueue` JSON）。
 */
@OptIn(ExperimentalMaterial3Api::class)
@Composable
fun LivingWorkbenchScreen(
    onBack: () -> Unit,
    onLaunchBackpackScan: () -> Unit,
    onLaunchCraftQueue: (queueJson: String) -> Unit,
    modifier: Modifier = Modifier,
    initialTab: LivingWorkbenchTab = LivingWorkbenchTab.CATALOG,
    viewModel: LivingWorkbenchViewModel? = null,
    snackbarHostState: SnackbarHostState = remember { SnackbarHostState() },
) {
    val context = LocalContext.current
    val resolvedVm: LivingWorkbenchViewModel = viewModel ?: viewModel(
        factory = remember(context, initialTab) {
            LivingWorkbenchViewModel.defaultFactory(context, initialTab)
        },
    )
    val state by resolvedVm.uiState.collectAsStateWithLifecycle()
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
        snackbarHost = { SnackbarHost(snackbarHostState) },
        topBar = {
            TopAppBar(
                title = {
                    Row(
                        verticalAlignment = Alignment.CenterVertically,
                        horizontalArrangement = Arrangement.spacedBy(8.dp),
                    ) {
                        Text(
                            text = stringResource(R.string.living_workbench_title),
                            maxLines = 1,
                            overflow = TextOverflow.Ellipsis,
                        )
                        if (!state.loading && state.activeTab == LivingWorkbenchTab.CATALOG) {
                            HandbookProgressPill(
                                label = stringResource(R.string.hb_exp_progress_pill_collected),
                                collected = state.activeCatalogCollectedCount,
                                total = state.activeCatalogTotal,
                                onClick = { progressSheetOpen = true },
                            )
                        }
                    }
                },
                navigationIcon = {
                    IconButton(onClick = onBack) {
                        Icon(
                            imageVector = Icons.AutoMirrored.Filled.ArrowBack,
                            contentDescription = stringResource(R.string.living_workbench_back),
                        )
                    }
                },
                actions = {
                    if (state.activeTab == LivingWorkbenchTab.CATALOG && state.catalogFilter.hasActiveFilters) {
                        TextButton(onClick = resolvedVm::resetCatalogFilters) {
                            Text(stringResource(R.string.living_filter_reset))
                        }
                    }
                    PetitHelpButton(workbenchId = "living")
                },
            )
        },
    ) { innerPadding ->
        Column(
            modifier = Modifier
                .fillMaxSize()
                .padding(innerPadding),
        ) {
            PrimaryTabRow(selectedTabIndex = state.activeTab.ordinal) {
                LivingWorkbenchTab.entries.forEach { tab ->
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
                    Text(
                        text = stringResource(R.string.living_craft_storage_error_banner),
                        style = MaterialTheme.typography.labelMedium,
                        color = MaterialTheme.colorScheme.onErrorContainer,
                        modifier = Modifier.padding(horizontal = 14.dp, vertical = 8.dp),
                    )
                }
            }

            if (state.loading) {
                Box(modifier = Modifier.fillMaxSize(), contentAlignment = Alignment.Center) {
                    Column(
                        horizontalAlignment = Alignment.CenterHorizontally,
                        verticalArrangement = Arrangement.spacedBy(12.dp),
                    ) {
                        CircularProgressIndicator()
                        Text(
                            text = stringResource(R.string.living_workbench_loading),
                            style = MaterialTheme.typography.bodyMedium,
                            color = MaterialTheme.colorScheme.onSurfaceVariant,
                        )
                    }
                }
            } else {
                when (state.activeTab) {
                    LivingWorkbenchTab.CATALOG -> LivingCatalogTab(
                        state = state,
                        onSelectCatalog = resolvedVm::selectCatalog,
                        onUpdateFilter = resolvedVm::updateCatalogFilter,
                        onResetFilters = resolvedVm::resetCatalogFilters,
                        onUndoClearFilters = resolvedVm::undoClearCatalogFilters,
                        onRemoveFilterChip = resolvedVm::removeCatalogFilterChip,
                        onToggleNeighborReaction = resolvedVm::toggleNeighborGiftReaction,
                        onNeighborCombinatorChange = resolvedVm::setNeighborGiftCombinator,
                        onClearNeighborFilter = resolvedVm::clearNeighborGiftFilter,
                        onToggleCollected = resolvedVm::toggleItemCollected,
                        onToggleWish = resolvedVm::toggleWishlistItem,
                        onEnqueueCraft = { id -> resolvedVm.enqueueCraftItem(id, 1) },
                        onOpenDetail = resolvedVm::openItemDetail,
                    )

                    LivingWorkbenchTab.WISHLIST -> LivingWishlistTab(
                        state = state,
                        onSelectAccount = resolvedVm::selectWishlistAccount,
                        onSetWishCount = resolvedVm::setWishlistItemCount,
                        onClearWishlist = resolvedVm::clearWishlist,
                        onOpenImportPreview = resolvedVm::openWishImportPreview,
                        onDismissImportPreview = resolvedVm::dismissWishImportPreview,
                        onUpdateImportDraft = resolvedVm::updateWishImportDraft,
                        onConfirmImport = resolvedVm::confirmWishImport,
                        resolveFurnitureName = { id ->
                            state.wishGroups.asSequence()
                                .flatMap { it.rows.asSequence() }
                                .firstOrNull { it.id == id }
                                ?.item?.name ?: id
                        },
                    )

                    LivingWorkbenchTab.BACKPACK -> LivingBackpackStockTab(
                        state = state,
                        onLaunchBackpackScan = onLaunchBackpackScan,
                        onSelectSubMode = resolvedVm::selectStockSubMode,
                        onUpdateQuery = resolvedVm::updateStockQuery,
                        onSelectCategory = resolvedVm::selectStockCategory,
                        onToggleMissingOnly = resolvedVm::toggleStockMissingOnly,
                        onToggleStockedOnly = resolvedVm::toggleStockStockedOnly,
                        onSelectBagSection = resolvedVm::selectBagSection,
                        onEditMaterialCount = resolvedVm::editMaterialCount,
                        onEditBagItemCount = resolvedVm::editBackpackItemCount,
                    )

                    LivingWorkbenchTab.CRAFT_QUEUE -> LivingCraftQueueTab(
                        state = state,
                        onUpdateAddQuery = resolvedVm::updateCraftAddQuery,
                        onUpdateProfitQuery = resolvedVm::updateProfitRankQuery,
                        onEnqueueItem = { id -> resolvedVm.enqueueCraftItem(id, 1) },
                        onSetItemCount = resolvedVm::setCraftItemCount,
                        onMoveItem = resolvedVm::moveCraftItem,
                        onRemoveItem = resolvedVm::removeCraftItem,
                        onClearQueue = resolvedVm::clearCraftQueue,
                        onSavePreset = resolvedVm::saveCurrentQueueAsPreset,
                        onLoadPreset = resolvedVm::loadPresetIntoQueue,
                        onDeletePreset = resolvedVm::deletePreset,
                        onLaunchCraftQueue = {
                            resolvedVm.buildCraftQueuePayloadJson()?.let(onLaunchCraftQueue)
                        },
                    )
                }
            }
        }
    }

    // 页头进度明细弹窗 (#1903)：家具与服饰均支持按分类 + 按套组（含未列套组）全选/清空与原位撤销
    if (progressSheetOpen && !state.loading) {
        val catalogName = stringResource(
            if (state.activeCatalogId == LivingCatalogId.FURNITURE) {
                R.string.living_bag_tab_furniture
            } else {
                R.string.living_bag_tab_clothing
            },
        )
        val noSetLabel = stringResource(R.string.hb_exp_progress_group_no_set)
        val setGroups = buildList {
            addAll(state.progressSetGroups)
            if (state.progressNoSetItemIds.isNotEmpty()) {
                add(
                    HandbookProgressGroup(
                        id = "__no_set__",
                        sectionKey = "set",
                        title = noSetLabel,
                        itemIds = state.progressNoSetItemIds,
                    ),
                )
            }
        }
        val sections = buildList {
            if (state.progressKindGroups.isNotEmpty()) {
                add(
                    HandbookProgressSection(
                        key = "kind",
                        title = stringResource(R.string.hb_exp_progress_sec_by_kind),
                        groups = state.progressKindGroups,
                    ),
                )
            }
            if (setGroups.isNotEmpty()) {
                add(
                    HandbookProgressSection(
                        key = "set",
                        title = stringResource(R.string.hb_exp_progress_sec_by_set),
                        groups = setGroups,
                    ),
                )
            }
        }
        HandbookProgressSheet(
            title = stringResource(R.string.hb_exp_progress_sheet_living_fmt, catalogName),
            allItemIds = state.activeAllItemIds,
            collectedIds = state.activeCollectedIds,
            sections = sections,
            undoState = state.activeProgressUndoState,
            onApplyBatch = resolvedVm::applyProgressBatch,
            onUndoBatch = resolvedVm::undoProgressBatch,
            onDismiss = { progressSheetOpen = false },
        )
    }
}
