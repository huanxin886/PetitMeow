package com.aliothmoon.maafw.ui.components

import androidx.compose.foundation.background
import androidx.compose.foundation.layout.Arrangement
import androidx.compose.foundation.layout.Box
import androidx.compose.foundation.layout.PaddingValues
import androidx.compose.foundation.layout.fillMaxWidth
import androidx.compose.foundation.layout.height
import androidx.compose.foundation.layout.padding
import androidx.compose.foundation.lazy.LazyColumn
import androidx.compose.foundation.lazy.itemsIndexed
import androidx.compose.foundation.lazy.rememberLazyListState
import androidx.compose.foundation.text.selection.SelectionContainer
import androidx.compose.material3.MaterialTheme
import androidx.compose.material3.Text
import androidx.compose.runtime.Composable
import androidx.compose.runtime.LaunchedEffect
import androidx.compose.runtime.getValue
import androidx.compose.runtime.mutableIntStateOf
import androidx.compose.runtime.mutableStateOf
import androidx.compose.runtime.remember
import androidx.compose.runtime.setValue
import androidx.compose.runtime.snapshotFlow
import androidx.compose.ui.Modifier
import androidx.compose.ui.platform.LocalContext
import androidx.compose.ui.res.stringResource
import androidx.compose.ui.text.font.FontWeight
import androidx.compose.ui.unit.dp
import androidx.compose.ui.unit.sp
import com.aliothmoon.maafw.R
import com.aliothmoon.maafw.theme.MaaIcons
import kotlinx.coroutines.flow.distinctUntilChanged

/**
 * 居中悬浮大圆角公告弹窗：用于首启欢迎公告与「设置 → 关于 → 查看欢迎信息」。
 *
 * - 纯原生 Compose `LazyColumn` 排版（无 WebView），按 `##` / `###` 自动切分左侧竖向导航栏标签；
 * - [showDontShowAgain] 为 true 时展示「下次公告更新前不再显示」复选框，内容可滚动且未滑到底部时灰显锁定；
 * - 勾选后点确认触发 [onDontShowAgain]，未勾选点确认或点遮罩/返回键触发 [onDismiss]。
 */
@Composable
fun MaaAnnouncementDialog(
    title: String,
    bodies: List<String>,
    onDismiss: () -> Unit,
    showDontShowAgain: Boolean = false,
    requireScrollToUnlock: Boolean = showDontShowAgain,
    hasUnreadIndicator: Boolean = showDontShowAgain,
    onDontShowAgain: () -> Unit = onDismiss,
) {
    if (bodies.isEmpty()) return

    val context = LocalContext.current
    val allLabel = stringResource(R.string.notice_dialog_all_announcements)
    val sections = remember(bodies) { parseAnnouncementSections(bodies) }
    val titledIndices = remember(sections) {
        sections.mapIndexedNotNull { idx, section -> if (section.title != null) idx else null }
    }

    var selectedTab by remember(bodies) { mutableIntStateOf(0) }
    var seenTabs by remember(bodies) { mutableStateOf(emptySet<Int>()) }
    var readSectionIndices by remember(bodies) { mutableStateOf(emptySet<Int>()) }
    var allContentRead by remember(bodies, requireScrollToUnlock) { mutableStateOf(!requireScrollToUnlock) }
    var dontShowChecked by remember(bodies) { mutableStateOf(false) }

    val tabs = remember(sections, titledIndices, allLabel, hasUnreadIndicator, seenTabs) {
        buildList {
            add(NoticeDialogTab(id = "all", label = allLabel))
            titledIndices.forEachIndexed { pos, secIdx ->
                val tabIdx = pos + 1
                val label = sections[secIdx].pillLabel ?: sections[secIdx].title.orEmpty()
                add(
                    NoticeDialogTab(
                        id = "sec_$secIdx",
                        label = label,
                        showUnreadDot = hasUnreadIndicator && tabIdx !in seenTabs,
                    ),
                )
            }
        }
    }

    val safeSelectedTab = selectedTab.coerceIn(0, tabs.lastIndex)
    val visibleSections = remember(sections, titledIndices, safeSelectedTab) {
        if (safeSelectedTab == 0) {
            sections
        } else {
            val secIdx = titledIndices.getOrNull(safeSelectedTab - 1)
            if (secIdx != null) listOf(sections[secIdx]) else sections
        }
    }
    val renderItems = remember(visibleSections) { buildAnnouncementItems(visibleSections) }
    val listState = rememberLazyListState()

    // 切换标签时先复位滚动再监听触底，避免上一标签的滚动位置误解锁当前标签
    LaunchedEffect(safeSelectedTab, renderItems, requireScrollToUnlock) {
        listState.scrollToItem(0)
        if (!requireScrollToUnlock || allContentRead) return@LaunchedEffect
        snapshotFlow {
            val info = listState.layoutInfo
            val total = info.totalItemsCount
            val lastVisible = info.visibleItemsInfo.lastOrNull()?.index ?: -1
            total > 0 && lastVisible >= total - 1 && !listState.canScrollForward
        }
            .distinctUntilChanged()
            .collect { reachedBottom ->
                if (!reachedBottom) return@collect
                if (safeSelectedTab == 0) {
                    allContentRead = true
                } else {
                    val secIdx = titledIndices.getOrNull(safeSelectedTab - 1)
                    if (secIdx != null) {
                        val updated = readSectionIndices + secIdx
                        readSectionIndices = updated
                        if (titledIndices.all { it in updated }) {
                            allContentRead = true
                        }
                    }
                }
            }
    }

    val checkboxEnabled = !requireScrollToUnlock || allContentRead

    MaaFloatingNoticeDialog(
        title = title,
        icon = MaaIcons.Announcement,
        tabs = tabs,
        selectedTabIndex = safeSelectedTab,
        onSelectTab = { index ->
            selectedTab = index
            if (index > 0) seenTabs = seenTabs + index
        },
        navStyle = NoticeNavStyle.TOP_PILLS,
        confirmText = stringResource(R.string.notice_dialog_confirm),
        onConfirm = {
            if (showDontShowAgain && checkboxEnabled && dontShowChecked) {
                onDontShowAgain()
            } else {
                onDismiss()
            }
        },
        onDismissRequest = onDismiss,
        showDontShowAgain = showDontShowAgain,
        dontShowAgainChecked = dontShowChecked,
        dontShowAgainEnabled = checkboxEnabled,
        onDontShowAgainChange = { dontShowChecked = it },
        dontShowAgainHint = stringResource(R.string.notice_dialog_read_to_bottom_hint),
    ) {
        val bodyStyle = MaterialTheme.typography.bodyMedium.copy(
            fontSize = 15.sp,
            lineHeight = 24.sp,
        )
        val bodyColor = MaterialTheme.colorScheme.onSurface.copy(alpha = 0.90f)
        val dividerColor = noticeSubtleDividerColor()
        val inlinePalette = rememberNoticeInlinePalette()
        val hasAnimated = remember(renderItems) {
            renderItems.any { item ->
                when (item) {
                    is AnnouncementRenderItem.SectionTitle -> hasAnimatedNoticeColor(item.title)
                    is AnnouncementRenderItem.Block -> blockHasAnimatedColor(item.block)
                    AnnouncementRenderItem.SectionDivider -> false
                }
            }
        }
        val animTimeState = rememberNoticeRainbowTimeState(hasAnimated)
        val openUrl: (String) -> Unit = remember(context) { { context.openExternalUrlSafe(it) } }

        LazyColumn(
            state = listState,
            modifier = Modifier
                .fillMaxWidth()
                .weight(1f, fill = false)
                .noticeLazyScrollbar(listState),
            verticalArrangement = Arrangement.spacedBy(14.dp),
            contentPadding = PaddingValues(end = 6.dp, bottom = 4.dp),
        ) {
            itemsIndexed(
                items = renderItems,
                key = { idx, _ -> "${safeSelectedTab}_$idx" },
            ) { _, item ->
                when (item) {
                    is AnnouncementRenderItem.SectionTitle -> SelectionContainer {
                        NoticeRichText(
                            text = item.title,
                            palette = inlinePalette,
                            highlightDates = false,
                            onExternalUrl = openUrl,
                            animTimeState = animTimeState,
                            style = MaterialTheme.typography.titleMedium.copy(
                                fontSize = 19.sp,
                                lineHeight = 26.sp,
                                fontWeight = FontWeight.Bold,
                            ),
                            color = MaterialTheme.colorScheme.onSurface,
                            modifier = Modifier
                                .fillMaxWidth()
                                .padding(top = if (item.isFirst) 0.dp else 4.dp),
                        )
                    }

                    AnnouncementRenderItem.SectionDivider -> Box(
                        modifier = Modifier
                            .fillMaxWidth()
                            .padding(vertical = 2.dp)
                            .height(1.dp)
                            .background(dividerColor),
                    )

                    is AnnouncementRenderItem.Block -> NoticeMarkdownBlockView(
                        block = item.block,
                        bodyStyle = bodyStyle,
                        bodyColor = bodyColor,
                        highlightDates = true,
                        onExternalUrl = openUrl,
                        inlinePalette = inlinePalette,
                        animTimeState = animTimeState,
                    )
                }
            }
        }
    }
}

private sealed interface AnnouncementRenderItem {
    data class SectionTitle(val title: String, val isFirst: Boolean) : AnnouncementRenderItem
    data object SectionDivider : AnnouncementRenderItem
    data class Block(val block: NoticeBlock) : AnnouncementRenderItem
}

private fun buildAnnouncementItems(sections: List<AnnouncementSection>): List<AnnouncementRenderItem> {
    val out = mutableListOf<AnnouncementRenderItem>()
    sections.forEachIndexed { index, section ->
        if (index > 0 && (section.title != null || sections[index - 1].title != null)) {
            out += AnnouncementRenderItem.SectionDivider
        }
        section.title?.let { out += AnnouncementRenderItem.SectionTitle(it, isFirst = index == 0) }
        parseNoticeMarkdownBlocks(section.body).forEach { block ->
            out += AnnouncementRenderItem.Block(block)
        }
    }
    return out
}
