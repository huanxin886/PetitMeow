package com.aliothmoon.maafw.ui.bazaar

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
import androidx.compose.foundation.BorderStroke
import androidx.compose.foundation.horizontalScroll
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
import androidx.compose.foundation.layout.heightIn
import androidx.compose.foundation.layout.padding
import androidx.compose.foundation.layout.size
import androidx.compose.foundation.layout.width
import androidx.compose.foundation.layout.widthIn
import androidx.compose.foundation.lazy.LazyColumn
import androidx.compose.foundation.lazy.items
import androidx.compose.foundation.rememberScrollState
import androidx.compose.foundation.shape.RoundedCornerShape
import androidx.compose.foundation.text.KeyboardOptions
import androidx.compose.foundation.verticalScroll
import androidx.compose.material.icons.Icons
import androidx.compose.material.icons.outlined.Add
import androidx.compose.material.icons.outlined.CalendarMonth
import androidx.compose.material.icons.outlined.Close
import androidx.compose.material.icons.outlined.ContentCopy
import androidx.compose.material.icons.outlined.DeleteSweep
import androidx.compose.material.icons.outlined.DocumentScanner
import androidx.compose.material.icons.outlined.Pause
import androidx.compose.material.icons.outlined.PlayArrow
import androidx.compose.material.icons.outlined.Remove
import androidx.compose.material.icons.outlined.SkipPrevious
import androidx.compose.material.icons.outlined.Storefront
import androidx.compose.material3.CircularProgressIndicator
import androidx.compose.material3.ExperimentalMaterial3Api
import androidx.compose.material3.HorizontalDivider
import androidx.compose.material3.Icon
import androidx.compose.material3.IconButton
import androidx.compose.material3.LinearProgressIndicator
import androidx.compose.material3.MaterialTheme
import androidx.compose.material3.OutlinedTextField
import androidx.compose.material3.Scaffold
import androidx.compose.material3.Surface
import androidx.compose.material3.Text
import androidx.compose.material3.TextButton
import androidx.compose.material3.TopAppBar
import androidx.compose.material3.TopAppBarDefaults
import androidx.compose.runtime.Composable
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
import androidx.compose.ui.text.input.KeyboardType
import androidx.compose.ui.text.style.TextOverflow
import androidx.compose.ui.unit.dp
import androidx.compose.ui.window.Dialog
import androidx.compose.ui.window.DialogProperties
import androidx.lifecycle.ViewModel
import androidx.lifecycle.ViewModelProvider
import androidx.lifecycle.compose.collectAsStateWithLifecycle
import androidx.lifecycle.viewmodel.compose.viewModel
import com.aliothmoon.maafw.R
import com.aliothmoon.maafw.bazaar.BazaarActivityCategory
import com.aliothmoon.maafw.bazaar.BazaarActivitySchedule
import com.aliothmoon.maafw.bazaar.BazaarActivityType
import com.aliothmoon.maafw.bazaar.BazaarDaySchedule
import com.aliothmoon.maafw.bazaar.BazaarItemCategory
import com.aliothmoon.maafw.bazaar.BazaarMarketItem
import com.aliothmoon.maafw.bazaar.BazaarMarketSortMode
import com.aliothmoon.maafw.bazaar.BazaarProfitSummary
import com.aliothmoon.maafw.bazaar.BazaarScheduleStatus
import com.aliothmoon.maafw.bazaar.MarketChannel
import com.aliothmoon.maafw.bazaar.MarketIssueCode
import com.aliothmoon.maafw.bazaar.StoryAuctionEngine
import com.aliothmoon.maafw.bazaar.StoryAuctionPhase
import com.aliothmoon.maafw.bazaar.StoryAuctionState
import com.aliothmoon.maafw.bazaar.StoryLineLengthStatus
import com.aliothmoon.maafw.bazaar.StorySelectionAction
import com.aliothmoon.maafw.capability.OfflineOcrEngine
import com.aliothmoon.maafw.constant.AppFiles
import com.aliothmoon.maafw.constant.AppPaths
import com.aliothmoon.maafw.theme.MaaDesignTokens
import com.aliothmoon.maafw.theme.MaaIcons
import com.aliothmoon.maafw.theme.MaaTheme
import com.aliothmoon.maafw.ui.components.MaaButton
import com.aliothmoon.maafw.ui.components.MaaCard
import com.aliothmoon.maafw.ui.components.MaaChoiceChip
import com.aliothmoon.maafw.ui.components.MaaEmptyState
import com.aliothmoon.maafw.ui.components.MaaOutlinedButton
import com.aliothmoon.maafw.ui.components.MaaToneBadge
import java.io.File
import java.time.format.DateTimeFormatter
import java.util.Locale

/** 星空街市轮换与梗力收购助手独立路由常量（零冲突设计，便于主壳挂接）。 */
object GalacticBazaarRoutes {
    const val GALACTIC_BAZAAR = "galactic_bazaar"
}

private val SHORT_DATE_FMT: DateTimeFormatter = DateTimeFormatter.ofPattern("MM-dd")

/**
 * 星空街市轮换日历与梗力收购助手独立 Compose 页面（语义对齐上游 #1523）。
 */
@OptIn(ExperimentalMaterial3Api::class)
@Composable
fun GalacticBazaarScreen(
    onBack: () -> Unit,
    modifier: Modifier = Modifier,
    ocrEngine: OfflineOcrEngine? = null,
) {
    val context = LocalContext.current
    val appContext = context.applicationContext
    val vm: BazaarAssistantViewModel = viewModel(
        factory = remember(context) {
            object : ViewModelProvider.Factory {
                @Suppress("UNCHECKED_CAST")
                override fun <T : ViewModel> create(modelClass: Class<T>): T =
                    BazaarAssistantViewModel(
                        localizedItemNameOf = { item -> context.getString(marketItemNameRes(item.id)) },
                    ) as T
            }
        },
    )
    val effectiveOcrEngine = remember(context, ocrEngine) {
        ocrEngine
            ?: OfflineOcrEngine.activeInstanceIfCreated()
            ?: OfflineOcrEngine(
                piRootProvider = {
                    runCatching { File(AppPaths.ROOT, AppFiles.PI_DIR) }
                        .getOrElse {
                            File(context.applicationContext.getExternalFilesDir(null) ?: context.applicationContext.filesDir, AppFiles.PI_DIR)
                        }
                },
                cacheDirProvider = { context.applicationContext.cacheDir },
            )
    }
    val uiState by vm.uiState.collectAsStateWithLifecycle()
    var showOcrDialog by rememberSaveable { mutableStateOf(false) }

    val imagePickerLauncher = rememberLauncherForActivityResult(
        contract = ActivityResultContracts.GetContent(),
    ) { uri: Uri? ->
        if (uri == null) return@rememberLauncherForActivityResult
        vm.runMarketShareImageOcr(
            copyImage = { copyShareImageToTempFile(appContext, uri) },
            imageReadErrorMessage = appContext.getString(R.string.bazaar_ocr_error_image_read),
            ocrEngine = effectiveOcrEngine,
        )
    }

    Scaffold(
        modifier = modifier.fillMaxSize(),
        containerColor = MaterialTheme.colorScheme.background,
        topBar = {
            TopAppBar(
                colors = TopAppBarDefaults.topAppBarColors(
                    containerColor = MaterialTheme.colorScheme.background,
                    titleContentColor = MaterialTheme.colorScheme.onBackground,
                ),
                title = {
                    Text(
                        text = stringResource(R.string.bazaar_screen_title),
                        maxLines = 1,
                        overflow = TextOverflow.Ellipsis,
                    )
                },
                navigationIcon = {
                    IconButton(onClick = onBack) {
                        Icon(
                            imageVector = MaaIcons.ArrowBack,
                            contentDescription = stringResource(R.string.common_back),
                        )
                    }
                },
                actions = {
                    IconButton(onClick = { showOcrDialog = true }) {
                        Icon(
                            imageVector = Icons.Outlined.DocumentScanner,
                            contentDescription = stringResource(R.string.bazaar_ocr_import_button),
                        )
                    }
                    IconButton(onClick = { vm.refreshCalendar() }) {
                        Icon(
                            imageVector = MaaIcons.Refresh,
                            contentDescription = stringResource(R.string.bazaar_action_refresh),
                        )
                    }
                    PetitHelpButton(workbenchId = "shop_bazaar")
                },
            )
        },
    ) { padding ->
        val pagePad = MaaTheme.style.layout.pageHorizontalPadding
        Column(
            modifier = Modifier
                .fillMaxSize()
                .padding(padding),
        ) {
            Row(
                modifier = Modifier
                    .fillMaxWidth()
                    .horizontalScroll(rememberScrollState())
                    .padding(horizontal = pagePad, vertical = MaaDesignTokens.Spacing.xs),
                horizontalArrangement = Arrangement.spacedBy(MaaDesignTokens.Spacing.xs),
            ) {
                MaaChoiceChip(
                    label = stringResource(R.string.bazaar_tab_rotation),
                    selected = uiState.activeTab == BazaarSectionTab.ROTATION_CALENDAR,
                    onClick = { vm.selectTab(BazaarSectionTab.ROTATION_CALENDAR) },
                )
                MaaChoiceChip(
                    label = stringResource(R.string.bazaar_tab_story_auction),
                    selected = uiState.activeTab == BazaarSectionTab.STORY_AUCTION,
                    onClick = { vm.selectTab(BazaarSectionTab.STORY_AUCTION) },
                )
                MaaChoiceChip(
                    label = stringResource(R.string.bazaar_tab_market_profit),
                    selected = uiState.activeTab == BazaarSectionTab.MARKET_PROFIT,
                    onClick = { vm.selectTab(BazaarSectionTab.MARKET_PROFIT) },
                )
            }

            when (uiState.activeTab) {
                BazaarSectionTab.ROTATION_CALENDAR -> RotationCalendarTabContent(
                    uiState = uiState,
                    pagePad = pagePad,
                    onSelectCategory = vm::selectActivityCategory,
                    onSelectStatus = vm::selectActivityStatus,
                    onOpenStoryAuction = { vm.selectTab(BazaarSectionTab.STORY_AUCTION) },
                )
                BazaarSectionTab.STORY_AUCTION -> StoryAuctionTabContent(
                    state = uiState.storyState,
                    pagePad = pagePad,
                    onEditDraft = vm::editStoryDraft,
                    onStart = vm::startStorySession,
                    onPause = vm::pauseStorySession,
                    onClear = vm::clearStorySession,
                    onCopyAction = { action ->
                        val picked = vm.consumeStory(action)
                        if (picked != null) {
                            copyPlainTextToClipboard(context, "bazaar_story", picked.text)
                            Toast.makeText(
                                context,
                                context.getString(
                                    R.string.bazaar_story_copied_fmt,
                                    picked.position,
                                    uiState.storyState.totalLines,
                                ),
                                Toast.LENGTH_SHORT,
                            ).show()
                        }
                    },
                    onCopyPrompt = { promptText ->
                        copyPlainTextToClipboard(context, "bazaar_story_prompt", promptText)
                        Toast.makeText(context, R.string.bazaar_story_prompt_copied, Toast.LENGTH_SHORT).show()
                    },
                )
                BazaarSectionTab.MARKET_PROFIT -> MarketProfitTabContent(
                    uiState = uiState,
                    pagePad = pagePad,
                    onOpenShareImageOcr = { showOcrDialog = true },
                    onSelectCategory = vm::updateMarketCategory,
                    onQueryChange = vm::updateMarketQuery,
                    onPriceBoundsChange = vm::updatePriceBounds,
                    onToggleProfitableOnly = vm::toggleProfitableOnly,
                    onSelectSort = vm::updateMarketSort,
                    onSelectMultiplier = vm::updateAuctionMultiplier,
                    onAdjustQuantity = vm::adjustBasketQuantity,
                    onClearBasket = vm::clearBasket,
                )
            }
        }
    }

    if (showOcrDialog) {
        MarketImageOcrImportDialog(
            state = uiState.ocrImport,
            onSelectChannel = vm::selectOcrChannel,
            onPickImage = { imagePickerLauncher.launch("image/*") },
            onClear = vm::clearOcrImport,
            onCopyJson = {
                val jsonText = vm.encodeCurrentOcrPayloadJson() ?: return@MarketImageOcrImportDialog
                copyPlainTextToClipboard(context, "bazaar_ocr_import_json", jsonText)
                Toast.makeText(context, R.string.bazaar_ocr_copied_toast, Toast.LENGTH_SHORT).show()
            },
            onCopySummary = {
                val summaryText = vm.formatCurrentOcrSummaryText() ?: return@MarketImageOcrImportDialog
                copyPlainTextToClipboard(context, "bazaar_ocr_summary", summaryText)
                Toast.makeText(context, R.string.bazaar_ocr_copied_toast, Toast.LENGTH_SHORT).show()
            },
            onDismiss = {
                vm.clearOcrImport()
                showOcrDialog = false
            },
        )
    }
}

@Composable
private fun RotationCalendarTabContent(
    uiState: BazaarAssistantUiState,
    pagePad: androidx.compose.ui.unit.Dp,
    onSelectCategory: (BazaarActivityCategory?) -> Unit,
    onSelectStatus: (BazaarScheduleStatus?) -> Unit,
    onOpenStoryAuction: () -> Unit,
) {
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
        item(key = "rotation_filters") {
            Column(verticalArrangement = Arrangement.spacedBy(MaaDesignTokens.Spacing.xs)) {
                Row(
                    modifier = Modifier
                        .fillMaxWidth()
                        .horizontalScroll(rememberScrollState()),
                    horizontalArrangement = Arrangement.spacedBy(6.dp),
                ) {
                    MaaChoiceChip(
                        label = stringResource(R.string.bazaar_filter_all),
                        selected = uiState.selectedActivityCategory == null,
                        onClick = { onSelectCategory(null) },
                    )
                    BazaarActivityCategory.entries.forEach { cat ->
                        MaaChoiceChip(
                            label = stringResource(activityCategoryRes(cat)),
                            selected = uiState.selectedActivityCategory == cat,
                            onClick = { onSelectCategory(cat) },
                        )
                    }
                }
                Row(
                    modifier = Modifier
                        .fillMaxWidth()
                        .horizontalScroll(rememberScrollState()),
                    horizontalArrangement = Arrangement.spacedBy(6.dp),
                ) {
                    MaaChoiceChip(
                        label = stringResource(R.string.bazaar_status_all),
                        selected = uiState.selectedActivityStatus == null,
                        onClick = { onSelectStatus(null) },
                    )
                    MaaChoiceChip(
                        label = stringResource(R.string.bazaar_status_active),
                        selected = uiState.selectedActivityStatus == BazaarScheduleStatus.ACTIVE,
                        onClick = { onSelectStatus(BazaarScheduleStatus.ACTIVE) },
                    )
                    MaaChoiceChip(
                        label = stringResource(R.string.bazaar_status_upcoming),
                        selected = uiState.selectedActivityStatus == BazaarScheduleStatus.UPCOMING,
                        onClick = { onSelectStatus(BazaarScheduleStatus.UPCOMING) },
                    )
                }
            }
        }

        if (uiState.schedules.isEmpty()) {
            item(key = "rotation_empty") {
                MaaCard {
                    MaaEmptyState(
                        icon = Icons.Outlined.CalendarMonth,
                        title = stringResource(R.string.bazaar_rotation_empty_title),
                        hint = stringResource(R.string.bazaar_rotation_empty_hint),
                    )
                }
            }
        } else {
            items(uiState.schedules, key = { it.rule.id }) { schedule ->
                RotationScheduleCard(
                    schedule = schedule,
                    onOpenStoryAuction = onOpenStoryAuction,
                )
            }
        }

        item(key = "upcoming_matrix") {
            UpcomingCalendarCard(days = uiState.upcomingCalendar)
        }
    }
}

@Composable
private fun RotationScheduleCard(
    schedule: BazaarActivitySchedule,
    onOpenStoryAuction: () -> Unit,
) {
    val palette = MaaTheme.palette
    val isActive = schedule.status == BazaarScheduleStatus.ACTIVE
    val rangeText = "${schedule.window.startDate.format(SHORT_DATE_FMT)} ~ ${schedule.window.endDate.format(SHORT_DATE_FMT)}"
    val nextRangeText = "${schedule.nextWindow.startDate.format(SHORT_DATE_FMT)} ~ ${schedule.nextWindow.endDate.format(SHORT_DATE_FMT)}"

    MaaCard(
        title = stringResource(activityTypeTitleRes(schedule.rule.type)),
        trailing = {
            MaaToneBadge(
                text = stringResource(
                    if (isActive) R.string.bazaar_status_active else R.string.bazaar_status_upcoming,
                ),
                tone = if (isActive) palette.success else palette.info,
            )
        },
    ) {
        Text(
            text = stringResource(activityTypeDescRes(schedule.rule.type)),
            style = MaterialTheme.typography.bodySmall,
            color = MaterialTheme.colorScheme.onSurfaceVariant,
        )
        Row(
            modifier = Modifier.fillMaxWidth(),
            horizontalArrangement = Arrangement.SpaceBetween,
            verticalAlignment = Alignment.CenterVertically,
        ) {
            Text(
                text = stringResource(
                    if (isActive) R.string.bazaar_window_current_fmt else R.string.bazaar_window_next_fmt,
                    rangeText,
                ),
                style = MaterialTheme.typography.bodySmall.copy(fontFeatureSettings = "tnum"),
                fontWeight = FontWeight.Medium,
            )
            Text(
                text = formatScheduleCountdown(
                    countdownMs = schedule.countdownMs,
                    isActive = isActive,
                ),
                style = MaterialTheme.typography.labelMedium.copy(fontFeatureSettings = "tnum"),
                fontWeight = FontWeight.SemiBold,
                color = if (isActive) palette.success.content else MaterialTheme.colorScheme.primary,
            )
        }
        Text(
            text = stringResource(R.string.bazaar_window_following_fmt, nextRangeText),
            style = MaterialTheme.typography.labelSmall.copy(fontFeatureSettings = "tnum"),
            color = MaterialTheme.colorScheme.onSurfaceVariant,
        )
        if (schedule.rule.type == BazaarActivityType.STORY_AUCTION) {
            Row(
                modifier = Modifier.fillMaxWidth(),
                horizontalArrangement = Arrangement.End,
            ) {
                MaaOutlinedButton(onClick = onOpenStoryAuction) {
                    Text(text = stringResource(R.string.bazaar_action_open_story_helper))
                }
            }
        }
    }
}

@OptIn(ExperimentalLayoutApi::class)
@Composable
private fun UpcomingCalendarCard(days: List<BazaarDaySchedule>) {
    MaaCard(title = stringResource(R.string.bazaar_calendar_14d_title)) {
        Column(verticalArrangement = Arrangement.spacedBy(MaaDesignTokens.Spacing.xs)) {
            days.forEachIndexed { idx, day ->
                if (idx > 0) {
                    HorizontalDivider(
                        color = MaterialTheme.colorScheme.outlineVariant.copy(alpha = 0.4f),
                    )
                }
                Row(
                    modifier = Modifier.fillMaxWidth(),
                    horizontalArrangement = Arrangement.spacedBy(MaaDesignTokens.Spacing.sm),
                    verticalAlignment = Alignment.Top,
                ) {
                    Column(horizontalAlignment = Alignment.Start) {
                        Text(
                            text = day.date.format(SHORT_DATE_FMT),
                            style = MaterialTheme.typography.labelMedium.copy(fontFeatureSettings = "tnum"),
                            fontWeight = if (day.isToday) FontWeight.Bold else FontWeight.Medium,
                            color = if (day.isToday) MaterialTheme.colorScheme.primary else MaterialTheme.colorScheme.onSurface,
                        )
                        if (day.isToday) {
                            Text(
                                text = stringResource(R.string.bazaar_calendar_today),
                                style = MaterialTheme.typography.labelSmall,
                                color = MaterialTheme.colorScheme.primary,
                            )
                        }
                    }
                    FlowRow(
                        modifier = Modifier.weight(1f),
                        horizontalArrangement = Arrangement.spacedBy(6.dp),
                        verticalArrangement = Arrangement.spacedBy(4.dp),
                    ) {
                        day.activeRules.forEach { rule ->
                            MaaToneBadge(
                                text = stringResource(activityTypeTitleRes(rule.type)),
                                tone = when (rule.category) {
                                    BazaarActivityCategory.INTERACTIVE -> MaaTheme.palette.info
                                    BazaarActivityCategory.PROFIT -> MaaTheme.palette.warning
                                    BazaarActivityCategory.COLLECTIBLE -> MaaTheme.palette.violet
                                },
                            )
                        }
                    }
                }
            }
        }
    }
}

@Composable
private fun StoryAuctionTabContent(
    state: StoryAuctionState,
    pagePad: androidx.compose.ui.unit.Dp,
    onEditDraft: (String) -> Unit,
    onStart: () -> Unit,
    onPause: () -> Unit,
    onClear: () -> Unit,
    onCopyAction: (StorySelectionAction) -> Unit,
    onCopyPrompt: (String) -> Unit,
) {
    var showPrompt by rememberSaveable { mutableStateOf(false) }
    val promptTemplate = stringResource(R.string.bazaar_story_prompt_template)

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
        item(key = "story_prompt_card") {
            MaaCard(
                title = stringResource(R.string.bazaar_story_prompt_title),
                trailing = {
                    TextButton(onClick = { showPrompt = !showPrompt }) {
                        Text(
                            text = stringResource(
                                if (showPrompt) R.string.bazaar_action_collapse else R.string.bazaar_action_expand,
                            ),
                        )
                    }
                },
            ) {
                Text(
                    text = stringResource(R.string.bazaar_story_prompt_hint),
                    style = MaterialTheme.typography.bodySmall,
                    color = MaterialTheme.colorScheme.onSurfaceVariant,
                )
                if (showPrompt) {
                    Surface(
                        shape = RoundedCornerShape(MaaTheme.style.radii.inner),
                        color = MaterialTheme.colorScheme.surfaceVariant.copy(alpha = 0.45f),
                        modifier = Modifier.fillMaxWidth(),
                    ) {
                        Text(
                            text = promptTemplate,
                            style = MaterialTheme.typography.bodySmall,
                            modifier = Modifier.padding(MaaDesignTokens.Spacing.sm),
                        )
                    }
                }
                Row(
                    modifier = Modifier.fillMaxWidth(),
                    horizontalArrangement = Arrangement.End,
                ) {
                    MaaOutlinedButton(onClick = { onCopyPrompt(promptTemplate) }) {
                        Icon(
                            imageVector = Icons.Outlined.ContentCopy,
                            contentDescription = null,
                            modifier = Modifier.size(16.dp),
                        )
                        Spacer(Modifier.size(6.dp))
                        Text(text = stringResource(R.string.bazaar_story_copy_prompt))
                    }
                }
            }
        }

        item(key = "story_session_card") {
            MaaCard(
                title = stringResource(R.string.bazaar_story_queue_title),
                trailing = {
                    MaaToneBadge(
                        text = "${state.cursor}/${state.totalLines}",
                        tone = when (state.phase) {
                            StoryAuctionPhase.RUNNING -> MaaTheme.palette.success
                            StoryAuctionPhase.DONE -> MaaTheme.palette.info
                            StoryAuctionPhase.PAUSED -> MaaTheme.palette.warning
                            StoryAuctionPhase.IDLE -> MaaTheme.palette.neutral
                        },
                    )
                },
            ) {
                if (state.totalLines > 0) {
                    LinearProgressIndicator(
                        progress = { state.progressFraction },
                        modifier = Modifier
                            .fillMaxWidth()
                            .height(6.dp)
                            .clip(RoundedCornerShape(3.dp)),
                    )
                }

                if (state.phase == StoryAuctionPhase.IDLE) {
                    OutlinedTextField(
                        value = state.draft,
                        onValueChange = onEditDraft,
                        label = { Text(text = stringResource(R.string.bazaar_story_input_label)) },
                        placeholder = { Text(text = stringResource(R.string.bazaar_story_input_placeholder)) },
                        minLines = 5,
                        maxLines = 10,
                        modifier = Modifier.fillMaxWidth(),
                    )
                } else {
                    state.currentLineText?.let { current ->
                        Text(
                            text = stringResource(R.string.bazaar_story_last_copied_fmt, current),
                            style = MaterialTheme.typography.bodySmall,
                            color = MaterialTheme.colorScheme.onSurfaceVariant,
                        )
                    }
                    state.nextLineText?.let { upcoming ->
                        Surface(
                            shape = RoundedCornerShape(MaaTheme.style.radii.inner),
                            color = MaterialTheme.colorScheme.primaryContainer.copy(alpha = 0.4f),
                            modifier = Modifier.fillMaxWidth(),
                        ) {
                            Text(
                                text = stringResource(R.string.bazaar_story_next_preview_fmt, upcoming),
                                style = MaterialTheme.typography.bodyMedium,
                                fontWeight = FontWeight.Medium,
                                modifier = Modifier.padding(MaaDesignTokens.Spacing.sm),
                            )
                        }
                    }
                }

                Row(
                    modifier = Modifier.fillMaxWidth(),
                    horizontalArrangement = Arrangement.spacedBy(MaaDesignTokens.Spacing.xs),
                ) {
                    when (state.phase) {
                        StoryAuctionPhase.IDLE, StoryAuctionPhase.PAUSED -> {
                            MaaButton(
                                onClick = onStart,
                                enabled = state.totalLines > 0,
                                modifier = Modifier.weight(1f),
                            ) {
                                Icon(
                                    imageVector = Icons.Outlined.PlayArrow,
                                    contentDescription = null,
                                    modifier = Modifier.size(16.dp),
                                )
                                Spacer(Modifier.size(4.dp))
                                Text(
                                    text = stringResource(
                                        if (state.phase == StoryAuctionPhase.IDLE) R.string.bazaar_story_start
                                        else R.string.bazaar_story_resume,
                                    ),
                                )
                            }
                        }
                        StoryAuctionPhase.RUNNING -> {
                            MaaButton(
                                onClick = { onCopyAction(StorySelectionAction.NEXT) },
                                enabled = state.remainingLines > 0,
                                modifier = Modifier.weight(1f),
                            ) {
                                Icon(
                                    imageVector = Icons.Outlined.ContentCopy,
                                    contentDescription = null,
                                    modifier = Modifier.size(16.dp),
                                )
                                Spacer(Modifier.size(4.dp))
                                Text(text = stringResource(R.string.bazaar_story_copy_next))
                            }
                            MaaOutlinedButton(onClick = onPause) {
                                Icon(
                                    imageVector = Icons.Outlined.Pause,
                                    contentDescription = null,
                                    modifier = Modifier.size(16.dp),
                                )
                            }
                        }
                        StoryAuctionPhase.DONE -> {
                            MaaToneBadge(
                                text = stringResource(R.string.bazaar_story_done_label),
                                tone = MaaTheme.palette.success,
                            )
                        }
                    }
                }

                if (state.phase != StoryAuctionPhase.IDLE) {
                    Row(
                        modifier = Modifier.fillMaxWidth(),
                        horizontalArrangement = Arrangement.spacedBy(MaaDesignTokens.Spacing.xs),
                    ) {
                        MaaOutlinedButton(
                            onClick = { onCopyAction(StorySelectionAction.PREVIOUS) },
                            enabled = state.cursor > 1,
                            modifier = Modifier.weight(1f),
                        ) {
                            Icon(
                                imageVector = Icons.Outlined.SkipPrevious,
                                contentDescription = null,
                                modifier = Modifier.size(16.dp),
                            )
                            Spacer(Modifier.size(4.dp))
                            Text(text = stringResource(R.string.bazaar_story_prev))
                        }
                        MaaOutlinedButton(
                            onClick = { onCopyAction(StorySelectionAction.REPEAT) },
                            enabled = state.cursor >= 1,
                            modifier = Modifier.weight(1f),
                        ) {
                            Text(text = stringResource(R.string.bazaar_story_repeat))
                        }
                        MaaOutlinedButton(onClick = onClear) {
                            Icon(
                                imageVector = Icons.Outlined.DeleteSweep,
                                contentDescription = stringResource(R.string.bazaar_story_clear),
                                modifier = Modifier.size(16.dp),
                            )
                        }
                    }
                }
            }
        }

        if (state.lines.isNotEmpty()) {
            item(key = "story_lines_preview") {
                MaaCard(title = stringResource(R.string.bazaar_story_list_preview_fmt, state.lines.size)) {
                    Column(verticalArrangement = Arrangement.spacedBy(6.dp)) {
                        state.lines.take(30).forEachIndexed { idx, line ->
                            val status = StoryAuctionEngine.evaluateLineLength(line)
                            val charCount = line.codePointCount(0, line.length)
                            Row(
                                modifier = Modifier.fillMaxWidth(),
                                horizontalArrangement = Arrangement.spacedBy(8.dp),
                                verticalAlignment = Alignment.CenterVertically,
                            ) {
                                Text(
                                    text = "${idx + 1}.",
                                    style = MaterialTheme.typography.labelSmall.copy(fontFeatureSettings = "tnum"),
                                    color = if (idx < state.cursor) {
                                        MaterialTheme.colorScheme.primary
                                    } else {
                                        MaterialTheme.colorScheme.onSurfaceVariant
                                    },
                                )
                                Text(
                                    text = line,
                                    style = MaterialTheme.typography.bodySmall,
                                    maxLines = 2,
                                    overflow = TextOverflow.Ellipsis,
                                    modifier = Modifier.weight(1f),
                                )
                                MaaToneBadge(
                                    text = "${charCount}c",
                                    tone = when (status) {
                                        StoryLineLengthStatus.IDEAL -> MaaTheme.palette.success
                                        StoryLineLengthStatus.TOO_SHORT -> MaaTheme.palette.neutral
                                        StoryLineLengthStatus.OVER_RECOMMENDED -> MaaTheme.palette.warning
                                    },
                                )
                            }
                        }
                    }
                }
            }
        }
    }
}

@Composable
private fun MarketProfitTabContent(
    uiState: BazaarAssistantUiState,
    pagePad: androidx.compose.ui.unit.Dp,
    onOpenShareImageOcr: () -> Unit,
    onSelectCategory: (BazaarItemCategory?) -> Unit,
    onQueryChange: (String) -> Unit,
    onPriceBoundsChange: (Int?, Int?) -> Unit,
    onToggleProfitableOnly: () -> Unit,
    onSelectSort: (BazaarMarketSortMode) -> Unit,
    onSelectMultiplier: (Int) -> Unit,
    onAdjustQuantity: (String, Int) -> Unit,
    onClearBasket: () -> Unit,
) {
    var minPriceDraft by rememberSaveable { mutableStateOf("") }
    var maxPriceDraft by rememberSaveable { mutableStateOf("") }
    val multiplierPresets = listOf(100, 115, 130, 150)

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
        item(key = "bazaar_ocr_import_entry") {
            MaaOutlinedButton(
                onClick = onOpenShareImageOcr,
                modifier = Modifier.fillMaxWidth(),
            ) {
                Icon(
                    imageVector = Icons.Outlined.DocumentScanner,
                    contentDescription = null,
                    modifier = Modifier.size(18.dp),
                )
                Spacer(Modifier.width(8.dp))
                Text(text = stringResource(R.string.bazaar_ocr_import_button))
            }
        }

        item(key = "profit_summary") {
            MarketProfitSummaryCard(
                summary = uiState.profitSummary,
                multiplierPct = uiState.marketFilter.auctionMultiplierPct,
                multiplierPresets = multiplierPresets,
                onSelectMultiplier = onSelectMultiplier,
                onClearBasket = onClearBasket,
            )
        }

        item(key = "market_filters") {
            MaaCard(title = stringResource(R.string.bazaar_market_filter_title)) {
                OutlinedTextField(
                    value = uiState.marketFilter.query,
                    onValueChange = onQueryChange,
                    label = { Text(text = stringResource(R.string.bazaar_market_search_hint)) },
                    singleLine = true,
                    modifier = Modifier.fillMaxWidth(),
                )
                Row(
                    modifier = Modifier.fillMaxWidth(),
                    horizontalArrangement = Arrangement.spacedBy(MaaDesignTokens.Spacing.xs),
                ) {
                    OutlinedTextField(
                        value = minPriceDraft,
                        onValueChange = { raw ->
                            val clean = raw.filter { it.isDigit() }.take(5)
                            minPriceDraft = clean
                            onPriceBoundsChange(clean.toIntOrNull(), maxPriceDraft.toIntOrNull())
                        },
                        label = { Text(text = stringResource(R.string.bazaar_market_min_price)) },
                        singleLine = true,
                        keyboardOptions = KeyboardOptions(keyboardType = KeyboardType.Number),
                        modifier = Modifier.weight(1f),
                    )
                    OutlinedTextField(
                        value = maxPriceDraft,
                        onValueChange = { raw ->
                            val clean = raw.filter { it.isDigit() }.take(5)
                            maxPriceDraft = clean
                            onPriceBoundsChange(minPriceDraft.toIntOrNull(), clean.toIntOrNull())
                        },
                        label = { Text(text = stringResource(R.string.bazaar_market_max_price)) },
                        singleLine = true,
                        keyboardOptions = KeyboardOptions(keyboardType = KeyboardType.Number),
                        modifier = Modifier.weight(1f),
                    )
                }
                Row(
                    modifier = Modifier
                        .fillMaxWidth()
                        .horizontalScroll(rememberScrollState()),
                    horizontalArrangement = Arrangement.spacedBy(6.dp),
                ) {
                    MaaChoiceChip(
                        label = stringResource(R.string.bazaar_filter_all),
                        selected = uiState.marketFilter.category == null,
                        onClick = { onSelectCategory(null) },
                    )
                    BazaarItemCategory.entries.forEach { cat ->
                        MaaChoiceChip(
                            label = stringResource(marketCategoryRes(cat)),
                            selected = uiState.marketFilter.category == cat,
                            onClick = { onSelectCategory(cat) },
                        )
                    }
                    MaaChoiceChip(
                        label = stringResource(R.string.bazaar_market_profitable_only),
                        selected = uiState.marketFilter.profitableOnly,
                        onClick = onToggleProfitableOnly,
                    )
                }
                Row(
                    modifier = Modifier
                        .fillMaxWidth()
                        .horizontalScroll(rememberScrollState()),
                    horizontalArrangement = Arrangement.spacedBy(6.dp),
                ) {
                    BazaarMarketSortMode.entries.forEach { mode ->
                        MaaChoiceChip(
                            label = stringResource(marketSortRes(mode)),
                            selected = uiState.marketFilter.sortMode == mode,
                            onClick = { onSelectSort(mode) },
                        )
                    }
                }
            }
        }

        if (uiState.filteredItems.isEmpty()) {
            item(key = "market_empty") {
                MaaCard {
                    MaaEmptyState(
                        icon = Icons.Outlined.Storefront,
                        title = stringResource(R.string.bazaar_market_empty_title),
                        hint = stringResource(R.string.bazaar_market_empty_hint),
                    )
                }
            }
        } else {
            items(uiState.filteredItems, key = { it.id }) { item ->
                MarketItemCard(
                    item = item,
                    multiplierPct = uiState.marketFilter.auctionMultiplierPct,
                    quantity = uiState.basketQuantities[item.id] ?: 0,
                    onAdjustQuantity = { delta -> onAdjustQuantity(item.id, delta) },
                )
            }
        }
    }
}

@Composable
private fun MarketProfitSummaryCard(
    summary: BazaarProfitSummary,
    multiplierPct: Int,
    multiplierPresets: List<Int>,
    onSelectMultiplier: (Int) -> Unit,
    onClearBasket: () -> Unit,
) {
    MaaCard(
        title = stringResource(R.string.bazaar_profit_summary_title),
        trailing = {
            if (summary.totalQuantity > 0) {
                TextButton(onClick = onClearBasket) {
                    Text(text = stringResource(R.string.bazaar_profit_clear_basket))
                }
            }
        },
    ) {
        Row(
            modifier = Modifier
                .fillMaxWidth()
                .horizontalScroll(rememberScrollState()),
            horizontalArrangement = Arrangement.spacedBy(6.dp),
            verticalAlignment = Alignment.CenterVertically,
        ) {
            Text(
                text = stringResource(R.string.bazaar_profit_multiplier_label),
                style = MaterialTheme.typography.labelSmall,
                color = MaterialTheme.colorScheme.onSurfaceVariant,
            )
            multiplierPresets.forEach { preset ->
                MaaChoiceChip(
                    label = "${preset}%",
                    selected = multiplierPct == preset,
                    onClick = { onSelectMultiplier(preset) },
                )
            }
        }
        Row(
            modifier = Modifier.fillMaxWidth(),
            horizontalArrangement = Arrangement.SpaceEvenly,
        ) {
            ProfitStatColumn(
                label = stringResource(R.string.bazaar_profit_gross),
                value = summary.grossRevenue.toString(),
            )
            ProfitStatColumn(
                label = stringResource(R.string.bazaar_profit_cost),
                value = summary.totalCost.toString(),
            )
            ProfitStatColumn(
                label = stringResource(R.string.bazaar_profit_net),
                value = if (summary.netProfit >= 0) "+${summary.netProfit}" else summary.netProfit.toString(),
            )
            ProfitStatColumn(
                label = stringResource(R.string.bazaar_profit_margin),
                value = String.format(Locale.US, "%.1f%%", summary.marginPct),
            )
        }
    }
}

@Composable
private fun ProfitStatColumn(label: String, value: String) {
    Column(horizontalAlignment = Alignment.CenterHorizontally) {
        Text(
            text = value,
            style = MaterialTheme.typography.titleMedium.copy(fontFeatureSettings = "tnum"),
            fontWeight = FontWeight.Bold,
        )
        Text(
            text = label,
            style = MaterialTheme.typography.labelSmall,
            color = MaterialTheme.colorScheme.onSurfaceVariant,
        )
    }
}

@Composable
private fun MarketItemCard(
    item: BazaarMarketItem,
    multiplierPct: Int,
    quantity: Int,
    onAdjustQuantity: (Int) -> Unit,
) {
    val unitRev = item.estimatedRevenue(1, multiplierPct)
    val unitProfit = item.estimatedProfit(1, multiplierPct = multiplierPct)
    val roi = item.roiPercent(multiplierPct)
    val profitTone = if (unitProfit >= 0L) MaaTheme.palette.success else MaaTheme.palette.warning

    MaaCard {
        Row(
            modifier = Modifier.fillMaxWidth(),
            horizontalArrangement = Arrangement.SpaceBetween,
            verticalAlignment = Alignment.CenterVertically,
        ) {
            Column(
                modifier = Modifier.weight(1f),
                verticalArrangement = Arrangement.spacedBy(2.dp),
            ) {
                Text(
                    text = stringResource(marketItemNameRes(item.id)),
                    style = MaterialTheme.typography.bodyMedium,
                    fontWeight = FontWeight.SemiBold,
                    maxLines = 1,
                    overflow = TextOverflow.Ellipsis,
                )
                Text(
                    text = stringResource(
                        R.string.bazaar_market_item_price_fmt,
                        unitRev,
                        item.referenceCost,
                        String.format(Locale.US, "%.0f", roi),
                    ),
                    style = MaterialTheme.typography.labelSmall.copy(fontFeatureSettings = "tnum"),
                    color = MaterialTheme.colorScheme.onSurfaceVariant,
                )
            }
            MaaToneBadge(
                text = if (unitProfit >= 0) "+$unitProfit" else unitProfit.toString(),
                tone = profitTone,
            )
            Row(verticalAlignment = Alignment.CenterVertically) {
                IconButton(
                    onClick = { onAdjustQuantity(-1) },
                    enabled = quantity > 0,
                ) {
                    Icon(
                        imageVector = Icons.Outlined.Remove,
                        contentDescription = stringResource(R.string.bazaar_market_qty_dec),
                        modifier = Modifier.size(18.dp),
                    )
                }
                Text(
                    text = quantity.toString(),
                    style = MaterialTheme.typography.bodyMedium.copy(fontFeatureSettings = "tnum"),
                    fontWeight = FontWeight.SemiBold,
                )
                IconButton(onClick = { onAdjustQuantity(1) }) {
                    Icon(
                        imageVector = Icons.Outlined.Add,
                        contentDescription = stringResource(R.string.bazaar_market_qty_inc),
                        modifier = Modifier.size(18.dp),
                    )
                }
            }
        }
    }
}

private const val MAX_SHARE_IMAGE_BYTES = 16L * 1024L * 1024L
private const val ORPHAN_SHARE_IMAGE_TTL_MS = 60L * 60L * 1000L

/** 清理超过 1 小时的孤儿 `share_*.img` 临时缓存文件，防止进程异常退出后长期堆积。 */
private fun cleanupOrphanShareTempFiles(tmpDir: File, nowMs: Long = System.currentTimeMillis()) {
    val files = tmpDir.listFiles() ?: return
    for (file in files) {
        if (!file.isFile) continue
        val name = file.name
        if (!name.startsWith("share_") || !name.endsWith(".img")) continue
        val ageMs = nowMs - file.lastModified()
        if (ageMs > ORPHAN_SHARE_IMAGE_TTL_MS) {
            runCatching { file.delete() }
        }
    }
}

/** 将 SAF 选中的分享图安全流式拷贝到私有缓存临时文件并仅解码图像边界宽度（零像素内存占用）。 */
private fun copyShareImageToTempFile(context: Context, uri: Uri): Pair<File, Int>? {
    val tmpDir = File(context.applicationContext.cacheDir, "bazaar-ocr-tmp").apply { mkdirs() }
    cleanupOrphanShareTempFiles(tmpDir)
    val tmpFile = File(tmpDir, "share_${System.nanoTime()}.img")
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
                    if (total > MAX_SHARE_IMAGE_BYTES) {
                        return null
                    }
                    out.write(buf, 0, read)
                }
                if (total <= 0L) return null
            }
        } ?: return null
        val opts = BitmapFactory.Options().apply { inJustDecodeBounds = true }
        BitmapFactory.decodeFile(tmpFile.absolutePath, opts)
        val width = opts.outWidth
        val height = opts.outHeight
        if (width <= 0 || height <= 0) return null
        copiedOk = true
        return tmpFile to width
    } finally {
        if (!copiedOk) {
            runCatching { tmpFile.delete() }
        }
    }
}

@Composable
private fun MarketImageOcrImportDialog(
    state: MarketOcrImportState,
    onSelectChannel: (MarketChannel) -> Unit,
    onPickImage: () -> Unit,
    onClear: () -> Unit,
    onCopyJson: () -> Unit,
    onCopySummary: () -> Unit,
    onDismiss: () -> Unit,
) {
    val scheme = MaterialTheme.colorScheme
    val maxHeight = (LocalConfiguration.current.screenHeightDp * 0.86f).coerceAtLeast(360f).dp

    Dialog(onDismissRequest = onDismiss, properties = DialogProperties(usePlatformDefaultWidth = false)) {
        Surface(
            modifier = Modifier
                .fillMaxWidth(0.94f)
                .widthIn(max = 560.dp)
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
                        text = stringResource(R.string.bazaar_ocr_dialog_title),
                        style = MaterialTheme.typography.titleMedium,
                        fontWeight = FontWeight.Bold,
                    )
                    IconButton(onClick = onDismiss) {
                        Icon(
                            imageVector = Icons.Outlined.Close,
                            contentDescription = stringResource(R.string.bazaar_ocr_close),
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
                    Text(
                        text = stringResource(R.string.bazaar_ocr_dialog_hint),
                        style = MaterialTheme.typography.bodySmall,
                        color = scheme.onSurfaceVariant,
                    )

                    Row(
                        modifier = Modifier.fillMaxWidth(),
                        horizontalArrangement = Arrangement.spacedBy(8.dp),
                    ) {
                        MaaChoiceChip(
                            label = stringResource(R.string.bazaar_ocr_channel_veg),
                            selected = state.channel == MarketChannel.VEGETABLE_PRICE,
                            onClick = { if (!state.parsing) onSelectChannel(MarketChannel.VEGETABLE_PRICE) },
                        )
                        MaaChoiceChip(
                            label = stringResource(R.string.bazaar_ocr_channel_shop),
                            selected = state.channel == MarketChannel.SHOP,
                            onClick = { if (!state.parsing) onSelectChannel(MarketChannel.SHOP) },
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
                            Text(text = stringResource(R.string.bazaar_ocr_parsing))
                        } else {
                            Icon(
                                imageVector = Icons.Outlined.DocumentScanner,
                                contentDescription = null,
                                modifier = Modifier.size(18.dp),
                            )
                            Spacer(Modifier.width(8.dp))
                            Text(
                                text = stringResource(
                                    if (state.hasResult) R.string.bazaar_ocr_repick_image
                                    else R.string.bazaar_ocr_pick_image,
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
                                text = stringResource(R.string.bazaar_ocr_error_engine_fmt, err),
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
                                        text = formatMarketIssueMessage(issue.code),
                                        style = MaterialTheme.typography.bodySmall,
                                        color = if (issue.isFatal) scheme.onErrorContainer else scheme.onTertiaryContainer,
                                        modifier = Modifier.padding(10.dp),
                                    )
                                }
                            }
                        }
                    }

                    val payload = state.payload
                    if (payload != null) {
                        if (state.owner.starCode.isNotBlank() || state.owner.authorName.isNotBlank() || state.owner.gameUid.isNotBlank()) {
                            MaaCard(title = stringResource(R.string.bazaar_ocr_identity_title)) {
                                if (state.owner.starCode.isNotBlank()) {
                                    Text(
                                        text = stringResource(R.string.bazaar_ocr_star_code_fmt, state.owner.starCode),
                                        style = MaterialTheme.typography.bodySmall,
                                        fontWeight = FontWeight.SemiBold,
                                    )
                                }
                                if (state.owner.authorName.isNotBlank()) {
                                    Text(
                                        text = stringResource(R.string.bazaar_ocr_nickname_fmt, state.owner.authorName),
                                        style = MaterialTheme.typography.bodySmall,
                                    )
                                }
                                if (state.owner.gameUid.isNotBlank()) {
                                    Text(
                                        text = stringResource(R.string.bazaar_ocr_uid_valid_fmt, state.owner.gameUid),
                                        style = MaterialTheme.typography.bodySmall,
                                        color = scheme.onSurfaceVariant,
                                    )
                                }
                            }
                        }

                        if (state.channel == MarketChannel.VEGETABLE_PRICE) {
                            MaaCard(title = stringResource(R.string.bazaar_ocr_veg_results_fmt, state.vegetableRows.size)) {
                                state.vegetableRows.forEachIndexed { idx, row ->
                                    if (idx > 0) HorizontalDivider(color = scheme.outlineVariant.copy(alpha = 0.4f))
                                    Row(
                                        modifier = Modifier.fillMaxWidth().padding(vertical = 4.dp),
                                        horizontalArrangement = Arrangement.SpaceBetween,
                                        verticalAlignment = Alignment.CenterVertically,
                                    ) {
                                        Text(
                                            text = row.cropName,
                                            style = MaterialTheme.typography.bodyMedium,
                                            fontWeight = FontWeight.Medium,
                                        )
                                        Text(
                                            text = stringResource(R.string.bazaar_ocr_veg_price_fmt, row.price),
                                            style = MaterialTheme.typography.bodyMedium.copy(fontFeatureSettings = "tnum"),
                                            fontWeight = FontWeight.SemiBold,
                                            color = scheme.primary,
                                        )
                                    }
                                }
                            }
                        } else {
                            MaaCard(title = stringResource(R.string.bazaar_ocr_shop_results_fmt, state.shopNames.size)) {
                                Column(verticalArrangement = Arrangement.spacedBy(4.dp)) {
                                    state.shopNames.forEachIndexed { idx, name ->
                                        Text(
                                            text = "${idx + 1}. $name",
                                            style = MaterialTheme.typography.bodySmall,
                                        )
                                    }
                                }
                            }
                        }

                        if (state.rejectedCount > 0) {
                            Text(
                                text = stringResource(R.string.bazaar_ocr_rejected_count_fmt, state.rejectedCount),
                                style = MaterialTheme.typography.labelSmall,
                                color = scheme.onSurfaceVariant,
                            )
                        }

                        Row(
                            modifier = Modifier.fillMaxWidth(),
                            horizontalArrangement = Arrangement.spacedBy(8.dp),
                        ) {
                            MaaOutlinedButton(
                                onClick = onCopySummary,
                                modifier = Modifier.weight(1f),
                            ) {
                                Icon(Icons.Outlined.ContentCopy, null, Modifier.size(16.dp))
                                Spacer(Modifier.width(4.dp))
                                Text(stringResource(R.string.bazaar_ocr_copy_summary), maxLines = 1, overflow = TextOverflow.Ellipsis)
                            }
                            MaaButton(
                                onClick = onCopyJson,
                                modifier = Modifier.weight(1f),
                            ) {
                                Icon(Icons.Outlined.ContentCopy, null, Modifier.size(16.dp))
                                Spacer(Modifier.width(4.dp))
                                Text(stringResource(R.string.bazaar_ocr_copy_json), maxLines = 1, overflow = TextOverflow.Ellipsis)
                            }
                        }
                    }
                }

                HorizontalDivider(color = scheme.outlineVariant)
                Row(
                    modifier = Modifier.fillMaxWidth().padding(horizontal = 16.dp, vertical = 8.dp),
                    horizontalArrangement = Arrangement.spacedBy(8.dp, Alignment.End),
                ) {
                    if (state.hasResult && !state.parsing) {
                        TextButton(onClick = onClear) {
                            Text(stringResource(R.string.bazaar_ocr_clear))
                        }
                    }
                    TextButton(onClick = onDismiss) {
                        Text(stringResource(R.string.bazaar_ocr_close))
                    }
                }
            }
        }
    }
}

@Composable
private fun formatMarketIssueMessage(code: MarketIssueCode): String = when (code) {
    MarketIssueCode.NOT_MARKET_IMAGE -> stringResource(R.string.bazaar_ocr_issue_not_market)
    MarketIssueCode.TYPE_MISMATCH -> stringResource(R.string.bazaar_ocr_issue_type_mismatch)
    MarketIssueCode.NO_DATA -> stringResource(R.string.bazaar_ocr_issue_no_data)
    MarketIssueCode.EXPIRED -> stringResource(R.string.bazaar_ocr_issue_expired)
    MarketIssueCode.UID_INVALID -> stringResource(R.string.bazaar_ocr_issue_uid_invalid)
    MarketIssueCode.TRUNCATED -> stringResource(R.string.bazaar_ocr_issue_truncated)
    else -> stringResource(R.string.bazaar_ocr_issue_generic_fmt, code.wireName)
}

private fun copyPlainTextToClipboard(context: Context, label: String, text: String) {
    val cm = context.getSystemService(Context.CLIPBOARD_SERVICE) as? ClipboardManager ?: return
    cm.setPrimaryClip(ClipData.newPlainText(label, text))
}

@Composable
private fun formatScheduleCountdown(countdownMs: Long, isActive: Boolean): String {
    val totalMinutes = (countdownMs / 60_000L).coerceAtLeast(0L)
    val days = totalMinutes / (24L * 60L)
    val hours = (totalMinutes % (24L * 60L)) / 60L
    val minutes = totalMinutes % 60L
    return if (days > 0L) {
        stringResource(
            if (isActive) R.string.bazaar_countdown_ends_days_fmt else R.string.bazaar_countdown_starts_days_fmt,
            days,
            hours,
        )
    } else {
        stringResource(
            if (isActive) R.string.bazaar_countdown_ends_hours_fmt else R.string.bazaar_countdown_starts_hours_fmt,
            hours,
            minutes,
        )
    }
}

@StringRes
private fun activityCategoryRes(category: BazaarActivityCategory): Int = when (category) {
    BazaarActivityCategory.INTERACTIVE -> R.string.bazaar_category_interactive
    BazaarActivityCategory.PROFIT -> R.string.bazaar_category_profit
    BazaarActivityCategory.COLLECTIBLE -> R.string.bazaar_category_collectible
}

@StringRes
private fun activityTypeTitleRes(type: BazaarActivityType): Int = when (type) {
    BazaarActivityType.STORY_AUCTION -> R.string.bazaar_activity_story_auction
    BazaarActivityType.RHYTHM_CHALLENGE -> R.string.bazaar_activity_rhythm_challenge
    BazaarActivityType.BRIDGE_FISHING -> R.string.bazaar_activity_bridge_fishing
    BazaarActivityType.AMILA_TABLE -> R.string.bazaar_activity_amila_table
    BazaarActivityType.STARLIGHT_EXCHANGE -> R.string.bazaar_activity_starlight_exchange
    BazaarActivityType.HEADWEAR_GIFTBOX -> R.string.bazaar_activity_headwear_giftbox
}

@StringRes
private fun activityTypeDescRes(type: BazaarActivityType): Int = when (type) {
    BazaarActivityType.STORY_AUCTION -> R.string.bazaar_activity_story_auction_desc
    BazaarActivityType.RHYTHM_CHALLENGE -> R.string.bazaar_activity_rhythm_challenge_desc
    BazaarActivityType.BRIDGE_FISHING -> R.string.bazaar_activity_bridge_fishing_desc
    BazaarActivityType.AMILA_TABLE -> R.string.bazaar_activity_amila_table_desc
    BazaarActivityType.STARLIGHT_EXCHANGE -> R.string.bazaar_activity_starlight_exchange_desc
    BazaarActivityType.HEADWEAR_GIFTBOX -> R.string.bazaar_activity_headwear_giftbox_desc
}

@StringRes
private fun marketCategoryRes(category: BazaarItemCategory): Int = when (category) {
    BazaarItemCategory.FURNITURE -> R.string.bazaar_market_cat_furniture
    BazaarItemCategory.DECOR -> R.string.bazaar_market_cat_decor
    BazaarItemCategory.HEADWEAR_BOX -> R.string.bazaar_market_cat_headwear
    BazaarItemCategory.AUCTION_LOT -> R.string.bazaar_market_cat_auction
}

@StringRes
private fun marketSortRes(sortMode: BazaarMarketSortMode): Int = when (sortMode) {
    BazaarMarketSortMode.PRICE_DESC -> R.string.bazaar_market_sort_price
    BazaarMarketSortMode.NET_PROFIT_DESC -> R.string.bazaar_market_sort_profit
    BazaarMarketSortMode.ROI_DESC -> R.string.bazaar_market_sort_roi
    BazaarMarketSortMode.COST_ASC -> R.string.bazaar_market_sort_cost
}

@StringRes
internal fun marketItemNameRes(itemId: String): Int = when (itemId) {
    "amila_card_table" -> R.string.bazaar_item_amila_card_table
    "star_castle_decor" -> R.string.bazaar_item_star_castle_decor
    "star_display_stand" -> R.string.bazaar_item_star_display_stand
    "star_stage" -> R.string.bazaar_item_star_stage
    "star_tent_lamp" -> R.string.bazaar_item_star_tent_lamp
    "star_note_pillar" -> R.string.bazaar_item_star_note_pillar
    "star_coffee_machine" -> R.string.bazaar_item_star_coffee_machine
    "star_popcorn_cart" -> R.string.bazaar_item_star_popcorn_cart
    "star_single_chair" -> R.string.bazaar_item_star_single_chair
    "star_cottage_decor" -> R.string.bazaar_item_star_cottage_decor
    "star_wind_chime" -> R.string.bazaar_item_star_wind_chime
    "star_magic_doll" -> R.string.bazaar_item_star_magic_doll
    "headwear_inequality_band" -> R.string.bazaar_item_headwear_inequality_band
    "star_note_fence" -> R.string.bazaar_item_star_note_fence
    else -> R.string.bazaar_item_unknown
}
