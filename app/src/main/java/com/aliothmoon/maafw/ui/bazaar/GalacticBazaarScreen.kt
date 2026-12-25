package com.aliothmoon.maafw.ui.bazaar

import android.content.ClipData
import android.content.ClipboardManager
import android.content.Context
import android.widget.Toast
import androidx.annotation.StringRes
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
import androidx.compose.foundation.layout.padding
import androidx.compose.foundation.layout.size
import androidx.compose.foundation.lazy.LazyColumn
import androidx.compose.foundation.lazy.items
import androidx.compose.foundation.rememberScrollState
import androidx.compose.foundation.shape.RoundedCornerShape
import androidx.compose.foundation.text.KeyboardOptions
import androidx.compose.material.icons.Icons
import androidx.compose.material.icons.outlined.Add
import androidx.compose.material.icons.outlined.CalendarMonth
import androidx.compose.material.icons.outlined.ContentCopy
import androidx.compose.material.icons.outlined.DeleteSweep
import androidx.compose.material.icons.outlined.Pause
import androidx.compose.material.icons.outlined.PlayArrow
import androidx.compose.material.icons.outlined.Remove
import androidx.compose.material.icons.outlined.SkipPrevious
import androidx.compose.material.icons.outlined.Storefront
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
import androidx.compose.ui.platform.LocalContext
import androidx.compose.ui.res.stringResource
import androidx.compose.ui.text.font.FontWeight
import androidx.compose.ui.text.input.KeyboardType
import androidx.compose.ui.text.style.TextOverflow
import androidx.compose.ui.unit.dp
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
import com.aliothmoon.maafw.bazaar.StoryAuctionEngine
import com.aliothmoon.maafw.bazaar.StoryAuctionPhase
import com.aliothmoon.maafw.bazaar.StoryAuctionState
import com.aliothmoon.maafw.bazaar.StoryLineLengthStatus
import com.aliothmoon.maafw.bazaar.StorySelectionAction
import com.aliothmoon.maafw.theme.MaaDesignTokens
import com.aliothmoon.maafw.theme.MaaIcons
import com.aliothmoon.maafw.theme.MaaTheme
import com.aliothmoon.maafw.ui.components.MaaButton
import com.aliothmoon.maafw.ui.components.MaaCard
import com.aliothmoon.maafw.ui.components.MaaChoiceChip
import com.aliothmoon.maafw.ui.components.MaaEmptyState
import com.aliothmoon.maafw.ui.components.MaaOutlinedButton
import com.aliothmoon.maafw.ui.components.MaaToneBadge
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
) {
    val context = LocalContext.current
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
    val uiState by vm.uiState.collectAsStateWithLifecycle()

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
                    IconButton(onClick = { vm.refreshCalendar() }) {
                        Icon(
                            imageVector = MaaIcons.Refresh,
                            contentDescription = stringResource(R.string.bazaar_action_refresh),
                        )
                    }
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
