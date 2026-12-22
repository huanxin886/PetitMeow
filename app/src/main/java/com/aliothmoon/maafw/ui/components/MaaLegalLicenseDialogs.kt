package com.aliothmoon.maafw.ui.components

import android.content.Context
import androidx.compose.foundation.background
import androidx.compose.foundation.layout.Arrangement
import androidx.compose.foundation.layout.Box
import androidx.compose.foundation.layout.Column
import androidx.compose.foundation.layout.PaddingValues
import androidx.compose.foundation.layout.fillMaxWidth
import androidx.compose.foundation.layout.height
import androidx.compose.foundation.layout.heightIn
import androidx.compose.foundation.layout.padding
import androidx.compose.foundation.layout.size
import androidx.compose.foundation.lazy.LazyColumn
import androidx.compose.foundation.lazy.LazyListState
import androidx.compose.foundation.lazy.itemsIndexed
import androidx.compose.foundation.lazy.rememberLazyListState
import androidx.compose.foundation.shape.RoundedCornerShape
import androidx.compose.foundation.text.selection.SelectionContainer
import androidx.compose.material3.CircularProgressIndicator
import androidx.compose.material3.MaterialTheme
import androidx.compose.material3.Surface
import androidx.compose.material3.Text
import androidx.compose.runtime.Composable
import androidx.compose.runtime.LaunchedEffect
import androidx.compose.runtime.getValue
import androidx.compose.runtime.mutableIntStateOf
import androidx.compose.runtime.mutableStateOf
import androidx.compose.runtime.remember
import androidx.compose.runtime.setValue
import androidx.compose.ui.Alignment
import androidx.compose.ui.Modifier
import androidx.compose.ui.graphics.Color
import androidx.compose.ui.platform.LocalContext
import androidx.compose.ui.res.stringResource
import androidx.compose.ui.text.TextStyle
import androidx.compose.ui.text.font.FontFamily
import androidx.compose.ui.text.font.FontWeight
import androidx.compose.ui.text.style.TextAlign
import androidx.compose.ui.unit.dp
import androidx.compose.ui.unit.sp
import com.aliothmoon.maafw.MaaDispatchers
import com.aliothmoon.maafw.R
import com.aliothmoon.maafw.constant.AppFiles
import com.aliothmoon.maafw.constant.AppPaths
import com.aliothmoon.maafw.theme.MaaDesignTokens
import com.aliothmoon.maafw.theme.MaaIcons
import kotlinx.coroutines.withContext
import timber.log.Timber
import java.io.File

private const val ASSET_LEGAL_DIR = "legal"
internal const val FILE_LICENSE = "LICENSE"
private const val FILE_THIRD_PARTY = "THIRD_PARTY_NOTICES.md"

private sealed interface LegalDocState {
    data object Loading : LegalDocState
    data class Loaded(
        val agplParagraphs: List<LicenseParagraph>,
        val agplLineCount: Int,
        val isAgplV3: Boolean,
        val thirdPartyBlocks: List<NoticeBlock>,
    ) : LegalDocState
}

/**
 * 居中悬浮「独立开源声明与开源许可」四标签弹窗：
 * 复用 [MaaFloatingNoticeDialog]（顶部胶囊标签 + 底部全宽确认按钮，与 [MaaAnnouncementDialog] 同规格），
 * 提供「全部内容 / 独立开源声明 / AGPL-3.0 开源许可 / 第三方组件许可」四个标签页。
 */
@Composable
fun MaaIndependentAndLicenseDialog(
    onDismiss: () -> Unit,
    fallbackLicense: String? = null,
    title: String = stringResource(R.string.settings_about_legal_title),
) {
    val context = LocalContext.current
    val tabAll = stringResource(R.string.settings_about_legal_tab_all)
    val tabIndependent = stringResource(R.string.settings_about_legal_tab_independent)
    val tabAgpl = stringResource(R.string.settings_about_legal_tab_agpl)
    val tabThirdParty = stringResource(R.string.settings_about_legal_tab_third_party)
    val independentNoticeText = stringResource(R.string.settings_about_independent_notice)
    val independentBlocks = remember(independentNoticeText) {
        parseNoticeMarkdownBlocks(independentNoticeText)
    }
    val tabs = remember(tabAll, tabIndependent, tabAgpl, tabThirdParty) {
        listOf(
            NoticeDialogTab(id = "all", label = tabAll),
            NoticeDialogTab(id = "independent", label = tabIndependent),
            NoticeDialogTab(id = "agpl", label = tabAgpl),
            NoticeDialogTab(id = "third_party", label = tabThirdParty),
        )
    }

    var selectedTab by remember { mutableIntStateOf(0) }
    var docState by remember(fallbackLicense) { mutableStateOf<LegalDocState>(LegalDocState.Loading) }
    val allListState = rememberLazyListState()
    val independentListState = rememberLazyListState()
    val agplListState = rememberLazyListState()
    val thirdPartyListState = rememberLazyListState()

    LaunchedEffect(fallbackLicense) {
        docState = LegalDocState.Loading
        docState = loadLegalDocState(context, fallbackLicense)
    }

    MaaFloatingNoticeDialog(
        title = title,
        icon = MaaIcons.License,
        tabs = tabs,
        selectedTabIndex = selectedTab,
        onSelectTab = { selectedTab = it },
        navStyle = NoticeNavStyle.TOP_PILLS,
        confirmText = stringResource(R.string.notice_dialog_confirm),
        onConfirm = onDismiss,
        onDismissRequest = onDismiss,
    ) {
        val bodyModifier = Modifier.fillMaxWidth().weight(1f, fill = false)
        when (selectedTab) {
            1 -> IndependentNoticeBody(
                blocks = independentBlocks,
                listState = independentListState,
                modifier = bodyModifier,
                onExternalUrl = { context.openExternalUrlSafe(it) },
            )

            else -> when (val current = docState) {
                LegalDocState.Loading -> LegalDocLoadingBody()

                is LegalDocState.Loaded -> when (selectedTab) {
                    0 -> AllLegalContentBody(
                        independentTitle = tabIndependent,
                        independentBlocks = independentBlocks,
                        agplTitle = tabAgpl,
                        agplParagraphs = current.agplParagraphs,
                        agplLineCount = current.agplLineCount,
                        isAgplV3 = current.isAgplV3,
                        thirdPartyTitle = tabThirdParty,
                        thirdPartyBlocks = current.thirdPartyBlocks,
                        listState = allListState,
                        modifier = bodyModifier,
                        onOpenLicenseTab = { selectedTab = 2 },
                        onExternalUrl = { context.openExternalUrlSafe(it) },
                    )

                    2 -> AgplLicenseBody(
                        paragraphs = current.agplParagraphs,
                        lineCount = current.agplLineCount,
                        isAgplV3 = current.isAgplV3,
                        listState = agplListState,
                        modifier = bodyModifier,
                        onExternalUrl = { context.openExternalUrlSafe(it) },
                    )

                    else -> ThirdPartyNoticesBody(
                        blocks = current.thirdPartyBlocks,
                        listState = thirdPartyListState,
                        modifier = bodyModifier,
                        onOpenLicenseTab = { selectedTab = 2 },
                        onExternalUrl = { context.openExternalUrlSafe(it) },
                    )
                }
            }
        }
    }
}

@Composable
private fun LegalDocLoadingBody() {
    Column(
        modifier = Modifier
            .fillMaxWidth()
            .heightIn(min = 180.dp)
            .padding(vertical = 32.dp),
        horizontalAlignment = Alignment.CenterHorizontally,
        verticalArrangement = Arrangement.spacedBy(12.dp, Alignment.CenterVertically),
    ) {
        CircularProgressIndicator(
            modifier = Modifier.size(28.dp),
            strokeWidth = MaaDesignTokens.Border.spinner,
        )
        Text(
            text = stringResource(R.string.notice_dialog_loading),
            style = MaterialTheme.typography.bodySmall,
            color = MaterialTheme.colorScheme.onSurfaceVariant,
        )
    }
}

@Composable
private fun IndependentNoticeBody(
    blocks: List<NoticeBlock>,
    listState: LazyListState,
    modifier: Modifier = Modifier,
    onExternalUrl: (String) -> Unit,
) {
    val bodyStyle = MaterialTheme.typography.bodyMedium.copy(
        fontSize = 15.sp,
        lineHeight = 24.sp,
    )
    val bodyColor = MaterialTheme.colorScheme.onSurface.copy(alpha = 0.90f)

    LazyColumn(
        state = listState,
        modifier = modifier.noticeLazyScrollbar(listState),
        verticalArrangement = Arrangement.spacedBy(12.dp),
        contentPadding = PaddingValues(end = 8.dp, bottom = 6.dp),
    ) {
        itemsIndexed(
            items = blocks,
            key = { idx, _ -> "ind_$idx" },
        ) { _, block ->
            NoticeMarkdownBlockView(
                block = block,
                bodyStyle = bodyStyle,
                bodyColor = bodyColor,
                highlightDates = false,
                onExternalUrl = onExternalUrl,
            )
        }
    }
}

@Composable
private fun AllLegalContentBody(
    independentTitle: String,
    independentBlocks: List<NoticeBlock>,
    agplTitle: String,
    agplParagraphs: List<LicenseParagraph>,
    agplLineCount: Int,
    isAgplV3: Boolean,
    thirdPartyTitle: String,
    thirdPartyBlocks: List<NoticeBlock>,
    listState: LazyListState,
    modifier: Modifier = Modifier,
    onOpenLicenseTab: () -> Unit,
    onExternalUrl: (String) -> Unit,
) {
    val primaryColor = MaterialTheme.colorScheme.primary
    val codeBg = MaterialTheme.colorScheme.surfaceContainerHighest
    val onSurface = MaterialTheme.colorScheme.onSurface
    val bodyColor = onSurface.copy(alpha = 0.88f)
    val subColor = MaterialTheme.colorScheme.onSurfaceVariant
    val dividerColor = noticeSubtleDividerColor()
    val noticeStyle = MaterialTheme.typography.bodyMedium.copy(
        fontSize = 14.5.sp,
        lineHeight = 23.sp,
    )
    val thirdPartyStyle = MaterialTheme.typography.bodySmall.copy(
        fontSize = 13.5.sp,
        lineHeight = 21.sp,
    )
    val sectionTitleStyle = MaterialTheme.typography.titleMedium.copy(
        fontSize = 17.sp,
        lineHeight = 24.sp,
        fontWeight = FontWeight.Bold,
    )

    LazyColumn(
        state = listState,
        modifier = modifier.noticeLazyScrollbar(listState),
        verticalArrangement = Arrangement.spacedBy(12.dp),
        contentPadding = PaddingValues(end = 8.dp, bottom = 6.dp),
    ) {
        item(key = "all_ind_title") {
            LegalSectionHeading(independentTitle, sectionTitleStyle, onSurface)
        }
        itemsIndexed(
            items = independentBlocks,
            key = { idx, _ -> "all_ind_$idx" },
        ) { _, block ->
            NoticeMarkdownBlockView(
                block = block,
                bodyStyle = noticeStyle,
                bodyColor = bodyColor,
                highlightDates = false,
                onExternalUrl = onExternalUrl,
            )
        }

        item(key = "all_div_1") { LegalSectionDivider(dividerColor) }
        item(key = "all_agpl_title") {
            LegalSectionHeading(agplTitle, sectionTitleStyle, onSurface)
        }
        if (agplParagraphs.isEmpty()) {
            item(key = "all_agpl_empty") {
                Text(
                    text = stringResource(R.string.notice_dialog_license_load_failed),
                    style = MaterialTheme.typography.bodyMedium,
                    color = subColor,
                )
            }
        } else {
            item(key = "all_agpl_badge") {
                AgplLicenseBadge(
                    lineCount = agplLineCount,
                    isAgplV3 = isAgplV3,
                    bgColor = codeBg,
                    textColor = subColor,
                )
            }
            itemsIndexed(
                items = agplParagraphs,
                key = { idx, _ -> "all_agpl_$idx" },
            ) { _, paragraph ->
                SelectionContainer {
                    AgplParagraphView(
                        paragraph = paragraph,
                        primaryColor = primaryColor,
                        codeBg = codeBg,
                        onSurface = onSurface,
                        bodyColor = bodyColor,
                        subColor = subColor,
                        onExternalUrl = onExternalUrl,
                    )
                }
            }
        }

        item(key = "all_div_2") { LegalSectionDivider(dividerColor) }
        item(key = "all_tp_title") {
            LegalSectionHeading(thirdPartyTitle, sectionTitleStyle, onSurface)
        }
        if (thirdPartyBlocks.isEmpty()) {
            item(key = "all_tp_empty") {
                Text(
                    text = stringResource(R.string.notice_dialog_third_party_load_failed),
                    style = MaterialTheme.typography.bodyMedium,
                    color = subColor,
                )
            }
        } else {
            itemsIndexed(
                items = thirdPartyBlocks,
                key = { idx, _ -> "all_tp_$idx" },
            ) { _, block ->
                NoticeMarkdownBlockView(
                    block = block,
                    bodyStyle = thirdPartyStyle,
                    bodyColor = bodyColor,
                    highlightDates = false,
                    onExternalUrl = onExternalUrl,
                    onInternalLink = { target ->
                        if (target.equals(FILE_LICENSE, ignoreCase = true) || target == "./$FILE_LICENSE") {
                            onOpenLicenseTab()
                        }
                    },
                )
            }
        }
    }
}

/**
 * 居中悬浮开源许可弹窗：复用 [MaaFloatingNoticeDialog]，提供「AGPL-3.0-only 全文」与「第三方许可」双标签。
 *
 * 完整 661 行原文在 `MaaDispatchers.IO` 异步读盘并按段落切分到原生 `LazyColumn` + `SelectionContainer`，
 * 优先读取 PI 解包目录副本，缺失时自动回退到 APK 内置 `assets/legal/` 兜底副本。
 */
@Composable
fun MaaLicenseDialog(
    onDismiss: () -> Unit,
    fallbackLicense: String? = null,
    title: String = stringResource(R.string.settings_about_license),
) {
    val context = LocalContext.current
    val tabAgpl = stringResource(R.string.notice_dialog_license_tab_agpl)
    val tabThirdParty = stringResource(R.string.notice_dialog_license_tab_third_party)
    val tabs = remember(tabAgpl, tabThirdParty) {
        listOf(
            NoticeDialogTab(id = "agpl", label = tabAgpl),
            NoticeDialogTab(id = "third_party", label = tabThirdParty),
        )
    }

    var selectedTab by remember { mutableIntStateOf(0) }
    var docState by remember(fallbackLicense) { mutableStateOf<LegalDocState>(LegalDocState.Loading) }
    val agplListState = rememberLazyListState()
    val thirdPartyListState = rememberLazyListState()

    LaunchedEffect(fallbackLicense) {
        docState = LegalDocState.Loading
        docState = loadLegalDocState(context, fallbackLicense)
    }

    MaaFloatingNoticeDialog(
        title = title,
        icon = MaaIcons.License,
        tabs = tabs,
        selectedTabIndex = selectedTab,
        onSelectTab = { selectedTab = it },
        confirmText = stringResource(R.string.notice_dialog_confirm),
        onConfirm = onDismiss,
        onDismissRequest = onDismiss,
    ) {
        when (val current = docState) {
            LegalDocState.Loading -> LegalDocLoadingBody()

            is LegalDocState.Loaded -> {
                val bodyModifier = Modifier.fillMaxWidth().weight(1f, fill = false)
                if (selectedTab == 0) {
                    AgplLicenseBody(
                        paragraphs = current.agplParagraphs,
                        lineCount = current.agplLineCount,
                        isAgplV3 = current.isAgplV3,
                        listState = agplListState,
                        modifier = bodyModifier,
                        onExternalUrl = { context.openExternalUrlSafe(it) },
                    )
                } else {
                    ThirdPartyNoticesBody(
                        blocks = current.thirdPartyBlocks,
                        listState = thirdPartyListState,
                        modifier = bodyModifier,
                        onOpenLicenseTab = { selectedTab = 0 },
                        onExternalUrl = { context.openExternalUrlSafe(it) },
                    )
                }
            }
        }
    }
}

@Composable
private fun AgplLicenseBody(
    paragraphs: List<LicenseParagraph>,
    lineCount: Int,
    isAgplV3: Boolean,
    listState: LazyListState,
    modifier: Modifier = Modifier,
    onExternalUrl: (String) -> Unit,
) {
    if (paragraphs.isEmpty()) {
        Text(
            text = stringResource(R.string.notice_dialog_license_load_failed),
            style = MaterialTheme.typography.bodyMedium,
            color = MaterialTheme.colorScheme.onSurfaceVariant,
            modifier = modifier.padding(vertical = 24.dp),
        )
        return
    }

    val primaryColor = MaterialTheme.colorScheme.primary
    val codeBg = MaterialTheme.colorScheme.surfaceContainerHighest
    val onSurface = MaterialTheme.colorScheme.onSurface
    val bodyColor = onSurface.copy(alpha = 0.88f)
    val subColor = MaterialTheme.colorScheme.onSurfaceVariant

    SelectionContainer(modifier = modifier) {
        LazyColumn(
            state = listState,
            modifier = Modifier
                .fillMaxWidth()
                .noticeLazyScrollbar(listState),
            verticalArrangement = Arrangement.spacedBy(12.dp),
            contentPadding = PaddingValues(end = 8.dp, bottom = 6.dp),
        ) {
            item(key = "spdx_badge") {
                AgplLicenseBadge(
                    lineCount = lineCount,
                    isAgplV3 = isAgplV3,
                    bgColor = codeBg,
                    textColor = subColor,
                )
            }

            itemsIndexed(
                items = paragraphs,
                key = { idx, _ -> "lic_$idx" },
            ) { _, paragraph ->
                AgplParagraphView(
                    paragraph = paragraph,
                    primaryColor = primaryColor,
                    codeBg = codeBg,
                    onSurface = onSurface,
                    bodyColor = bodyColor,
                    subColor = subColor,
                    onExternalUrl = onExternalUrl,
                )
            }
        }
    }
}

@Composable
private fun AgplParagraphView(
    paragraph: LicenseParagraph,
    primaryColor: Color,
    codeBg: Color,
    onSurface: Color,
    bodyColor: Color,
    subColor: Color,
    onExternalUrl: (String) -> Unit,
) {
    when (paragraph.kind) {
        LicenseParagraphKind.CenteredTitle -> Text(
            text = paragraph.text,
            style = MaterialTheme.typography.titleSmall.copy(
                fontSize = 14.sp,
                lineHeight = 20.sp,
                fontWeight = FontWeight.Bold,
            ),
            color = onSurface,
            textAlign = TextAlign.Center,
            modifier = Modifier
                .fillMaxWidth()
                .padding(top = 6.dp, bottom = 2.dp),
        )

        LicenseParagraphKind.CopyrightHeader -> Text(
            text = buildBareUrlText(paragraph.text, primaryColor, onExternalUrl),
            style = MaterialTheme.typography.bodySmall.copy(
                fontSize = 12.5.sp,
                lineHeight = 19.sp,
                fontWeight = FontWeight.Medium,
            ),
            color = subColor,
            modifier = Modifier.fillMaxWidth(),
        )

        LicenseParagraphKind.SectionHeading -> Text(
            text = paragraph.text,
            style = MaterialTheme.typography.titleSmall.copy(
                fontSize = 13.5.sp,
                lineHeight = 20.sp,
                fontWeight = FontWeight.SemiBold,
            ),
            color = onSurface,
            modifier = Modifier
                .fillMaxWidth()
                .padding(top = 6.dp),
        )

        LicenseParagraphKind.SubClause -> Text(
            text = buildBareUrlText(paragraph.text, primaryColor, onExternalUrl),
            style = MaterialTheme.typography.bodySmall.copy(
                fontSize = 12.8.sp,
                lineHeight = 20.sp,
            ),
            color = bodyColor,
            modifier = Modifier
                .fillMaxWidth()
                .padding(start = 12.dp),
        )

        LicenseParagraphKind.NoticeTemplate -> Surface(
            shape = RoundedCornerShape(10.dp),
            color = codeBg.copy(alpha = 0.55f),
            modifier = Modifier.fillMaxWidth(),
        ) {
            Text(
                text = buildBareUrlText(paragraph.text, primaryColor, onExternalUrl),
                style = MaterialTheme.typography.bodySmall.copy(
                    fontFamily = FontFamily.Monospace,
                    fontSize = 11.5.sp,
                    lineHeight = 17.5.sp,
                ),
                color = bodyColor,
                modifier = Modifier.padding(horizontal = 12.dp, vertical = 10.dp),
            )
        }

        LicenseParagraphKind.Body -> Text(
            text = buildBareUrlText(paragraph.text, primaryColor, onExternalUrl),
            style = MaterialTheme.typography.bodySmall.copy(
                fontSize = 13.sp,
                lineHeight = 20.5.sp,
            ),
            color = bodyColor,
            modifier = Modifier.fillMaxWidth(),
        )
    }
}

@Composable
private fun ThirdPartyNoticesBody(
    blocks: List<NoticeBlock>,
    listState: LazyListState,
    modifier: Modifier = Modifier,
    onOpenLicenseTab: () -> Unit,
    onExternalUrl: (String) -> Unit,
) {
    if (blocks.isEmpty()) {
        Text(
            text = stringResource(R.string.notice_dialog_third_party_load_failed),
            style = MaterialTheme.typography.bodyMedium,
            color = MaterialTheme.colorScheme.onSurfaceVariant,
            modifier = modifier.padding(vertical = 24.dp),
        )
        return
    }

    val bodyStyle = MaterialTheme.typography.bodySmall.copy(
        fontSize = 13.5.sp,
        lineHeight = 21.sp,
    )
    val bodyColor = MaterialTheme.colorScheme.onSurface.copy(alpha = 0.88f)

    LazyColumn(
        state = listState,
        modifier = modifier.noticeLazyScrollbar(listState),
        verticalArrangement = Arrangement.spacedBy(12.dp),
        contentPadding = PaddingValues(end = 8.dp, bottom = 6.dp),
    ) {
        itemsIndexed(
            items = blocks,
            key = { idx, _ -> "tp_$idx" },
        ) { _, block ->
            NoticeMarkdownBlockView(
                block = block,
                bodyStyle = bodyStyle,
                bodyColor = bodyColor,
                highlightDates = false,
                onExternalUrl = onExternalUrl,
                onInternalLink = { target ->
                    if (target.equals(FILE_LICENSE, ignoreCase = true) || target == "./$FILE_LICENSE") {
                        onOpenLicenseTab()
                    }
                },
            )
        }
    }
}

@Composable
private fun LegalSectionHeading(text: String, style: TextStyle, color: Color) {
    SelectionContainer {
        Text(text = text, style = style, color = color, modifier = Modifier.fillMaxWidth())
    }
}

@Composable
private fun LegalSectionDivider(color: Color) {
    Box(
        modifier = Modifier
            .fillMaxWidth()
            .padding(vertical = 4.dp)
            .height(1.dp)
            .background(color),
    )
}

@Composable
private fun AgplLicenseBadge(
    lineCount: Int,
    isAgplV3: Boolean,
    bgColor: Color,
    textColor: Color,
) {
    val badgeText = if (isAgplV3) {
        stringResource(R.string.notice_dialog_license_badge, lineCount)
    } else {
        stringResource(R.string.notice_dialog_license_lines_badge, lineCount)
    }
    Surface(
        shape = RoundedCornerShape(8.dp),
        color = bgColor,
    ) {
        Text(
            text = badgeText,
            style = MaterialTheme.typography.labelSmall.copy(
                fontFamily = FontFamily.Monospace,
                fontSize = 11.5.sp,
                fontWeight = FontWeight.Medium,
            ),
            color = textColor,
            modifier = Modifier.padding(horizontal = 10.dp, vertical = 5.dp),
        )
    }
}

private suspend fun loadLegalDocState(
    context: Context,
    fallbackLicense: String?,
): LegalDocState.Loaded = withContext(MaaDispatchers.IO) {
    val agplRaw = readLegalDocument(context, FILE_LICENSE)
        ?: fallbackLicense?.takeIf(String::isNotBlank)
    val thirdPartyRaw = readLegalDocument(context, FILE_THIRD_PARTY)
    LegalDocState.Loaded(
        agplParagraphs = agplRaw?.let(::parseLicenseParagraphs).orEmpty(),
        agplLineCount = agplRaw?.let(::countExactLines) ?: 0,
        isAgplV3 = agplRaw?.let(::isAgplV3FullText) == true,
        thirdPartyBlocks = thirdPartyRaw?.let(::parseNoticeMarkdownBlocks).orEmpty(),
    )
}

/** 优先读取 PI 解包根下的许可文件；缺失或读取失败时回退到 APK 内置 `assets/legal/` 副本 */
private fun readLegalDocument(context: Context, fileName: String): String? {
    runCatching {
        val piFile = File(File(AppPaths.ROOT, AppFiles.PI_DIR), fileName)
        if (piFile.isFile && piFile.canRead()) {
            piFile.readText(Charsets.UTF_8).takeIf(String::isNotBlank)
        } else {
            null
        }
    }
        .onFailure { Timber.w(it, "Failed to read PI legal document %s, falling back to bundled asset", fileName) }
        .getOrNull()
        ?.let { return it }

    return runCatching {
        context.assets.open("$ASSET_LEGAL_DIR/$fileName")
            .bufferedReader(Charsets.UTF_8)
            .use { it.readText() }
            .takeIf(String::isNotBlank)
    }
        .onFailure { Timber.w(it, "Failed to read bundled legal asset %s", fileName) }
        .getOrNull()
}
