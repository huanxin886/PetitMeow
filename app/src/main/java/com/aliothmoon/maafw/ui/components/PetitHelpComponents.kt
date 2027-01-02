package com.aliothmoon.maafw.ui.components

import android.content.Context
import android.content.Intent
import android.widget.Toast
import androidx.annotation.StringRes
import androidx.compose.animation.AnimatedVisibility
import androidx.compose.foundation.BorderStroke
import androidx.compose.foundation.layout.Arrangement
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
import androidx.compose.foundation.lazy.rememberLazyListState
import androidx.compose.foundation.rememberScrollState
import androidx.compose.foundation.shape.RoundedCornerShape
import androidx.compose.foundation.verticalScroll
import androidx.compose.material.icons.Icons
import androidx.compose.material.icons.outlined.Build
import androidx.compose.material.icons.outlined.Explore
import androidx.compose.material.icons.outlined.Lightbulb
import androidx.compose.material.icons.outlined.Search
import androidx.compose.material.icons.outlined.WarningAmber
import androidx.compose.material3.FilledTonalButton
import androidx.compose.material3.HorizontalDivider
import androidx.compose.material3.Icon
import androidx.compose.material3.IconButton
import androidx.compose.material3.LocalContentColor
import androidx.compose.material3.MaterialTheme
import androidx.compose.material3.Surface
import androidx.compose.material3.Text
import androidx.compose.runtime.Composable
import androidx.compose.runtime.LaunchedEffect
import androidx.compose.runtime.getValue
import androidx.compose.runtime.mutableStateOf
import androidx.compose.runtime.produceState
import androidx.compose.runtime.remember
import androidx.compose.runtime.saveable.rememberSaveable
import androidx.compose.runtime.setValue
import androidx.compose.runtime.staticCompositionLocalOf
import androidx.compose.ui.Alignment
import androidx.compose.ui.Modifier
import androidx.compose.ui.graphics.Color
import androidx.compose.ui.platform.LocalConfiguration
import androidx.compose.ui.platform.LocalContext
import androidx.compose.ui.res.stringResource
import androidx.compose.ui.text.font.FontFamily
import androidx.compose.ui.text.font.FontWeight
import androidx.compose.ui.text.style.TextOverflow
import androidx.compose.ui.unit.Dp
import androidx.compose.ui.unit.dp
import androidx.core.net.toUri
import com.aliothmoon.maafw.MaaDispatchers
import com.aliothmoon.maafw.R
import com.aliothmoon.maafw.constant.AppFiles
import com.aliothmoon.maafw.constant.AppPaths
import com.aliothmoon.maafw.diagnostics.DiagnosticAction
import com.aliothmoon.maafw.diagnostics.HelpErrorEntry
import com.aliothmoon.maafw.diagnostics.HelpIndexDocument
import com.aliothmoon.maafw.diagnostics.HelpIndexRepository
import com.aliothmoon.maafw.diagnostics.HelpSceneEntry
import com.aliothmoon.maafw.diagnostics.ObsErrorStrings
import com.aliothmoon.maafw.i18n.AppLocales
import com.aliothmoon.maafw.theme.MaaDesignTokens
import com.aliothmoon.maafw.theme.MaaIcons
import com.aliothmoon.maafw.theme.MaaTheme
import io.github.huanxin886.petitmeow.core.logging.ObservabilityErrorCode
import kotlinx.coroutines.withContext
import timber.log.Timber
import java.io.File

internal const val HELP_SCENE_ACTION_OPEN_WIZARD = "OPEN_WIZARD"

/** 根层下发给所有二级工作台页面，使工作台 [PetitHelpSheet] 可一键进入 L3 离线帮助中心。 */
val LocalOpenHelpCenter = staticCompositionLocalOf<(() -> Unit)?> { null }

/**
 * 解析离线帮助索引所在 PI 根目录；目录尚未创建时返回外部或私有兜底目录，交由 [HelpIndexRepository.load] 安全判空。
 */
internal fun resolveHelpPiRoot(context: Context): File =
    runCatching { File(AppPaths.ROOT, AppFiles.PI_DIR) }
        .getOrElse {
            val base = context.getExternalFilesDir(null) ?: context.filesDir
            File(base, AppFiles.PI_DIR)
        }

/**
 * 在系统浏览器中打开经 [HelpIndexRepository.buildOfficialDocUrl] 或 [ObsErrorStrings.buildOfficialDocUrl]
 * 校验拼接的受信官网链接，阻断任何非 `https://petitmeow.cn` 地址。
 */
internal fun openTrustedOfficialDocUrl(context: Context, url: String) {
    val safeUrl = url.takeIf { it.startsWith("${ObsErrorStrings.OFFICIAL_DOCS_ORIGIN}/") }
        ?: "${ObsErrorStrings.OFFICIAL_DOCS_ORIGIN}/docs/"
    val launched = runCatching {
        val intent = Intent(Intent.ACTION_VIEW, safeUrl.toUri())
            .addFlags(Intent.FLAG_ACTIVITY_NEW_TASK)
        context.startActivity(intent)
        true
    }.onFailure { err ->
        Timber.w(err, "Failed to open official help url: %s", safeUrl)
    }.getOrDefault(false)
    if (!launched) {
        Toast.makeText(context, R.string.help_open_browser_failed, Toast.LENGTH_SHORT).show()
    }
}

/**
 * 全仓统一的页面上下文帮助按钮（顶栏 `?` 图标，统一使用 [MaaIcons.Help]）。
 * 点击弹出轻量原生 Compose [PetitHelpSheet]，离线读取 `help_index.json` 对应工作台速查卡。
 */
@Composable
fun PetitHelpButton(
    workbenchId: String,
    modifier: Modifier = Modifier,
    tint: Color = Color.Unspecified,
    iconButtonSize: Dp? = null,
    onOpenHelpCenter: (() -> Unit)? = null,
) {
    var sheetVisible by rememberSaveable(workbenchId) { mutableStateOf(false) }
    val effectiveOpenHelpCenter = onOpenHelpCenter ?: LocalOpenHelpCenter.current
    val buttonModifier = if (iconButtonSize != null) modifier.size(iconButtonSize) else modifier
    IconButton(
        onClick = { sheetVisible = true },
        modifier = buttonModifier,
    ) {
        Icon(
            imageVector = MaaIcons.Help,
            contentDescription = stringResource(R.string.help_button_cd),
            tint = if (tint == Color.Unspecified) LocalContentColor.current else tint,
        )
    }
    if (sheetVisible) {
        PetitHelpSheet(
            workbenchId = workbenchId,
            onDismiss = { sheetVisible = false },
            onOpenHelpCenter = effectiveOpenHelpCenter?.let { openCenter ->
                {
                    sheetVisible = false
                    openCenter()
                }
            },
        )
    }
}

/**
 * 主导航顶栏全局离线帮助中心入口按钮（与 [PetitHelpButton] 保持完全一致的 [MaaIcons.Help] 轮廓问号风格）。
 */
@Composable
fun PetitHelpCenterIconButton(
    onClick: () -> Unit,
    modifier: Modifier = Modifier,
    tint: Color = Color.Unspecified,
) {
    IconButton(
        onClick = onClick,
        modifier = modifier,
    ) {
        Icon(
            imageVector = MaaIcons.Help,
            contentDescription = stringResource(R.string.help_center_button_cd),
            tint = if (tint == Color.Unspecified) LocalContentColor.current else tint,
        )
    }
}

/**
 * 单页面/工作台上下文速查抽屉：
 * 消费 `HelpIndexRepository.findWorkbench(workbenchId)`，展示一句话用途、1-3 步编号速查、
 * 高频踩坑提示及底部「在官网查看图文详解」受信深链；索引未就绪时优雅降级提示，绝不崩溃。
 */
@Composable
fun PetitHelpSheet(
    workbenchId: String,
    onDismiss: () -> Unit,
    onOpenHelpCenter: (() -> Unit)? = null,
) {
    val context = LocalContext.current
    val configuration = LocalConfiguration.current
    val isEnglish = remember(configuration) {
        AppLocales.currentProjectTag().equals("en", ignoreCase = true)
    }
    val helpIndex by produceState<HelpIndexDocument?>(initialValue = null, context) {
        value = withContext(MaaDispatchers.IO) {
            HelpIndexRepository.load(resolveHelpPiRoot(context))
        }
    }
    val entry = remember(helpIndex, workbenchId) { helpIndex?.findWorkbench(workbenchId) }
    val copy = entry?.localized(isEnglish)
    val title = copy?.title?.takeIf(String::isNotBlank) ?: stringResource(R.string.help_sheet_fallback_title)
    val summary = copy?.summary?.takeIf(String::isNotBlank) ?: stringResource(R.string.help_sheet_fallback_summary)
    val steps = copy?.steps.orEmpty().filter(String::isNotBlank)
    val pitfalls = copy?.pitfalls.orEmpty().filter(String::isNotBlank)
    val onlineUrl = entry?.officialDocUrl(isEnglish)
        ?: HelpIndexRepository.buildOfficialDocUrl(docSlug = "manual", isEnglish = isEnglish)

    val scheme = MaterialTheme.colorScheme
    val palette = MaaTheme.palette

    MaaModalSheet(onDismiss = onDismiss) { sheetModifier ->
        Column(
            modifier = sheetModifier,
            verticalArrangement = Arrangement.spacedBy(MaaDesignTokens.Spacing.sm),
        ) {
            MaaSheetHeader(
                title = title,
                onClose = onDismiss,
            )

            Column(
                modifier = Modifier
                    .weight(1f)
                    .fillMaxWidth()
                    .verticalScroll(rememberScrollState()),
                verticalArrangement = Arrangement.spacedBy(MaaDesignTokens.Spacing.sm),
            ) {
                // 一句话用途总结卡
                Surface(
                    modifier = Modifier.fillMaxWidth(),
                    shape = RoundedCornerShape(MaaTheme.style.radii.card),
                    color = scheme.surfaceContainerHigh,
                ) {
                    Text(
                        text = summary,
                        style = MaterialTheme.typography.bodyMedium,
                        color = scheme.onSurface,
                        modifier = Modifier.padding(MaaDesignTokens.Spacing.md),
                    )
                }

                // 1-3 步编号速查
                if (steps.isNotEmpty()) {
                    Surface(
                        modifier = Modifier.fillMaxWidth(),
                        shape = RoundedCornerShape(MaaTheme.style.radii.card),
                        color = scheme.surface,
                        border = BorderStroke(MaaDesignTokens.Separator.thickness, scheme.outlineVariant),
                    ) {
                        Column(
                            modifier = Modifier.padding(MaaDesignTokens.Spacing.md),
                            verticalArrangement = Arrangement.spacedBy(8.dp),
                        ) {
                            Text(
                                text = stringResource(R.string.help_sheet_steps_title),
                                style = MaterialTheme.typography.titleSmall,
                                fontWeight = FontWeight.SemiBold,
                                color = scheme.primary,
                            )
                            steps.forEachIndexed { idx, step ->
                                Row(
                                    modifier = Modifier.fillMaxWidth(),
                                    horizontalArrangement = Arrangement.spacedBy(8.dp),
                                    verticalAlignment = Alignment.Top,
                                ) {
                                    Text(
                                        text = "${idx + 1}.",
                                        style = MaterialTheme.typography.bodyMedium.copy(
                                            fontWeight = FontWeight.SemiBold,
                                            fontFeatureSettings = "tnum",
                                        ),
                                        color = scheme.primary,
                                    )
                                    Text(
                                        text = step,
                                        style = MaterialTheme.typography.bodyMedium,
                                        color = scheme.onSurface,
                                        modifier = Modifier.weight(1f),
                                    )
                                }
                            }
                        }
                    }
                }

                // 高频踩坑提示
                if (pitfalls.isNotEmpty()) {
                    Surface(
                        modifier = Modifier.fillMaxWidth(),
                        shape = RoundedCornerShape(MaaTheme.style.radii.card),
                        color = palette.warning.container.copy(alpha = 0.45f),
                        border = BorderStroke(
                            MaaDesignTokens.Separator.thickness,
                            palette.warning.content.copy(alpha = 0.35f),
                        ),
                    ) {
                        Column(
                            modifier = Modifier.padding(MaaDesignTokens.Spacing.md),
                            verticalArrangement = Arrangement.spacedBy(6.dp),
                        ) {
                            Row(
                                verticalAlignment = Alignment.CenterVertically,
                                horizontalArrangement = Arrangement.spacedBy(6.dp),
                            ) {
                                Icon(
                                    imageVector = Icons.Outlined.WarningAmber,
                                    contentDescription = null,
                                    tint = palette.warning.content,
                                    modifier = Modifier.size(16.dp),
                                )
                                Text(
                                    text = stringResource(R.string.help_sheet_pitfalls_title),
                                    style = MaterialTheme.typography.titleSmall,
                                    fontWeight = FontWeight.SemiBold,
                                    color = palette.warning.content,
                                )
                            }
                            pitfalls.forEach { pitfall ->
                                Row(
                                    modifier = Modifier.fillMaxWidth(),
                                    horizontalArrangement = Arrangement.spacedBy(6.dp),
                                    verticalAlignment = Alignment.Top,
                                ) {
                                    Text(
                                        text = "•",
                                        style = MaterialTheme.typography.bodySmall,
                                        color = palette.warning.content,
                                    )
                                    Text(
                                        text = pitfall,
                                        style = MaterialTheme.typography.bodySmall,
                                        color = scheme.onSurface,
                                        modifier = Modifier.weight(1f),
                                    )
                                }
                            }
                        }
                    }
                }
            }

            HorizontalDivider(
                thickness = MaaDesignTokens.Separator.thickness,
                color = scheme.outlineVariant,
            )

            Row(
                modifier = Modifier
                    .fillMaxWidth()
                    .padding(top = MaaDesignTokens.Spacing.xs, bottom = MaaDesignTokens.Spacing.md),
                horizontalArrangement = Arrangement.spacedBy(MaaDesignTokens.Spacing.sm),
                verticalAlignment = Alignment.CenterVertically,
            ) {
                if (onOpenHelpCenter != null) {
                    MaaOutlinedButton(onClick = onOpenHelpCenter) {
                        Text(
                            text = stringResource(R.string.help_sheet_open_center),
                            maxLines = 1,
                        )
                    }
                }
                MaaButton(
                    onClick = { openTrustedOfficialDocUrl(context, onlineUrl) },
                    modifier = Modifier.weight(1f),
                ) {
                    Icon(
                        imageVector = MaaIcons.ExternalLink,
                        contentDescription = null,
                        modifier = Modifier.size(16.dp),
                    )
                    Spacer(Modifier.width(6.dp))
                    Text(
                        text = stringResource(R.string.help_sheet_open_online_doc),
                        maxLines = 1,
                        overflow = TextOverflow.Ellipsis,
                    )
                }
            }
        }
    }
}

/**
 * L3 离线精简帮助中心：
 * 纯原生 Compose 可折叠 7 大场景卡片（消费 `HelpIndexRepository.listHelpScenes()`，彻底告别旧重型 Markdown 散文墙），
 * 顶部带快捷「搜索全部设置/任务/错码」与「重新运行 90 秒上手向导」入口，每张卡片支持应用内动作跳转与官网图文深链。
 */
@Composable
fun OfflineHelpCenterSheet(
    onDismiss: () -> Unit,
    onOpenUnifiedSearch: () -> Unit,
    onRerunQuickSetupWizard: () -> Unit,
    onExecuteSceneAction: (actionType: String, docSlug: String, isEnglish: Boolean) -> Unit,
    initialExpandedSceneId: String? = null,
) {
    val context = LocalContext.current
    val configuration = LocalConfiguration.current
    val isEnglish = remember(configuration) {
        AppLocales.currentProjectTag().equals("en", ignoreCase = true)
    }
    val helpIndex by produceState<HelpIndexDocument?>(initialValue = null, context) {
        value = withContext(MaaDispatchers.IO) {
            HelpIndexRepository.load(resolveHelpPiRoot(context))
        }
    }
    val scenes = remember(helpIndex) { helpIndex?.listHelpScenes().orEmpty() }
    var expandedSceneId by rememberSaveable(initialExpandedSceneId) {
        mutableStateOf(initialExpandedSceneId)
    }
    val listState = rememberLazyListState()

    LaunchedEffect(scenes, initialExpandedSceneId) {
        val targetId = initialExpandedSceneId?.takeIf(String::isNotBlank) ?: return@LaunchedEffect
        val idx = scenes.indexOfFirst { it.id.equals(targetId, ignoreCase = true) }
        if (idx >= 0) {
            expandedSceneId = scenes[idx].id
            // 顶部有 2 个非场景条目（快捷操作条 + 标题）
            listState.animateScrollToItem(idx + 2)
        }
    }

    MaaModalSheet(onDismiss = onDismiss) { sheetModifier ->
        Column(
            modifier = sheetModifier,
            verticalArrangement = Arrangement.spacedBy(MaaDesignTokens.Spacing.sm),
        ) {
            MaaSheetHeader(
                title = stringResource(R.string.help_center_title),
                onClose = onDismiss,
            )

            LazyColumn(
                state = listState,
                modifier = Modifier
                    .weight(1f)
                    .fillMaxWidth(),
                verticalArrangement = Arrangement.spacedBy(MaaDesignTokens.Spacing.sm),
                contentPadding = PaddingValues(bottom = MaaDesignTokens.Spacing.lg),
            ) {
                // 顶部快捷操作：统一全量搜索 + 重跑 90 秒上手向导
                item(key = "help_center_shortcuts") {
                    Column(
                        modifier = Modifier.fillMaxWidth(),
                        verticalArrangement = Arrangement.spacedBy(MaaDesignTokens.Spacing.xs),
                    ) {
                        MaaButton(
                            onClick = {
                                onDismiss()
                                onOpenUnifiedSearch()
                            },
                            modifier = Modifier.fillMaxWidth(),
                        ) {
                            Icon(
                                imageVector = Icons.Outlined.Search,
                                contentDescription = null,
                                modifier = Modifier.size(18.dp),
                            )
                            Spacer(Modifier.width(6.dp))
                            Text(
                                text = stringResource(R.string.help_center_search_entry),
                                maxLines = 1,
                                overflow = TextOverflow.Ellipsis,
                            )
                        }
                        MaaOutlinedButton(
                            onClick = {
                                onDismiss()
                                onRerunQuickSetupWizard()
                            },
                            modifier = Modifier.fillMaxWidth(),
                        ) {
                            Icon(
                                imageVector = Icons.Outlined.Explore,
                                contentDescription = null,
                                modifier = Modifier.size(18.dp),
                            )
                            Spacer(Modifier.width(6.dp))
                            Text(
                                text = stringResource(R.string.help_center_rerun_wizard),
                                maxLines = 1,
                                overflow = TextOverflow.Ellipsis,
                            )
                        }
                    }
                }

                item(key = "help_center_heading") {
                    Text(
                        text = stringResource(R.string.help_center_scenes_heading),
                        style = MaterialTheme.typography.titleSmall,
                        fontWeight = FontWeight.SemiBold,
                        color = MaterialTheme.colorScheme.onSurfaceVariant,
                        modifier = Modifier.padding(top = MaaDesignTokens.Spacing.xs),
                    )
                }

                if (scenes.isEmpty()) {
                    item(key = "help_center_empty") {
                        MaaEmptyState(
                            icon = MaaIcons.Help,
                            title = stringResource(R.string.help_center_empty_title),
                            hint = stringResource(R.string.help_center_empty_hint),
                            action = {
                                MaaOutlinedButton(
                                    onClick = {
                                        openTrustedOfficialDocUrl(
                                            context = context,
                                            url = HelpIndexRepository.buildOfficialDocUrl(
                                                docSlug = "guide",
                                                isEnglish = isEnglish,
                                            ),
                                        )
                                    },
                                ) {
                                    Icon(
                                        imageVector = MaaIcons.ExternalLink,
                                        contentDescription = null,
                                        modifier = Modifier.size(16.dp),
                                    )
                                    Spacer(Modifier.width(6.dp))
                                    Text(stringResource(R.string.help_sheet_open_online_doc))
                                }
                            },
                        )
                    }
                } else {
                    items(scenes, key = { it.id }) { scene ->
                        val isExpanded = expandedSceneId == scene.id
                        HelpSceneCard(
                            scene = scene,
                            isEnglish = isEnglish,
                            expanded = isExpanded,
                            onToggle = {
                                expandedSceneId = if (isExpanded) null else scene.id
                            },
                            onExecuteAction = {
                                onExecuteSceneAction(scene.actionType, scene.docSlug, isEnglish)
                            },
                            onOpenOnlineDoc = {
                                openTrustedOfficialDocUrl(context, scene.officialDocUrl(isEnglish))
                            },
                        )
                    }
                }
            }
        }
    }
}

@OptIn(ExperimentalLayoutApi::class)
@Composable
private fun HelpSceneCard(
    scene: HelpSceneEntry,
    isEnglish: Boolean,
    expanded: Boolean,
    onToggle: () -> Unit,
    onExecuteAction: () -> Unit,
    onOpenOnlineDoc: () -> Unit,
) {
    val scheme = MaterialTheme.colorScheme
    val palette = MaaTheme.palette
    val copy = scene.localized(isEnglish)
    val steps = copy.steps.filter(String::isNotBlank)
    val tips = copy.tips.filter(String::isNotBlank)
    val actionLabelRes = resolveHelpSceneActionLabelRes(scene.actionType)

    Surface(
        modifier = Modifier.fillMaxWidth(),
        shape = RoundedCornerShape(MaaTheme.style.radii.card),
        color = scheme.surface,
        border = BorderStroke(
            width = if (expanded) 1.dp else MaaDesignTokens.Separator.thickness,
            color = if (expanded) scheme.primary.copy(alpha = 0.55f) else scheme.outlineVariant,
        ),
    ) {
        Column(modifier = Modifier.fillMaxWidth()) {
            Row(
                modifier = Modifier
                    .fillMaxWidth()
                    .maaClickable(pressScale = false, onClick = onToggle)
                    .padding(MaaDesignTokens.Spacing.md),
                verticalAlignment = Alignment.CenterVertically,
                horizontalArrangement = Arrangement.spacedBy(MaaDesignTokens.Spacing.sm),
            ) {
                Column(
                    modifier = Modifier.weight(1f),
                    verticalArrangement = Arrangement.spacedBy(2.dp),
                ) {
                    Text(
                        text = copy.title.ifBlank { scene.id },
                        style = MaterialTheme.typography.titleSmall,
                        fontWeight = FontWeight.SemiBold,
                        color = scheme.onSurface,
                    )
                    if (copy.summary.isNotBlank()) {
                        Text(
                            text = copy.summary,
                            style = MaterialTheme.typography.bodySmall,
                            color = scheme.onSurfaceVariant,
                            maxLines = if (expanded) Int.MAX_VALUE else 2,
                            overflow = TextOverflow.Ellipsis,
                        )
                    }
                }
                MaaExpandChevron(expanded = expanded)
            }

            AnimatedVisibility(
                visible = expanded,
                enter = cardExpandTransition(),
                exit = cardCollapseTransition(),
            ) {
                Column(
                    modifier = Modifier
                        .fillMaxWidth()
                        .padding(
                            start = MaaDesignTokens.Spacing.md,
                            end = MaaDesignTokens.Spacing.md,
                            bottom = MaaDesignTokens.Spacing.md,
                        ),
                    verticalArrangement = Arrangement.spacedBy(8.dp),
                ) {
                    HorizontalDivider(
                        thickness = MaaDesignTokens.Separator.thickness,
                        color = scheme.outlineVariant.copy(alpha = 0.65f),
                    )
                    if (steps.isNotEmpty()) {
                        Column(verticalArrangement = Arrangement.spacedBy(4.dp)) {
                            steps.forEachIndexed { idx, step ->
                                Row(
                                    modifier = Modifier.fillMaxWidth(),
                                    horizontalArrangement = Arrangement.spacedBy(6.dp),
                                    verticalAlignment = Alignment.Top,
                                ) {
                                    Text(
                                        text = "${idx + 1}.",
                                        style = MaterialTheme.typography.bodySmall.copy(
                                            fontWeight = FontWeight.SemiBold,
                                            fontFeatureSettings = "tnum",
                                        ),
                                        color = scheme.primary,
                                    )
                                    Text(
                                        text = step,
                                        style = MaterialTheme.typography.bodySmall,
                                        color = scheme.onSurface,
                                        modifier = Modifier.weight(1f),
                                    )
                                }
                            }
                        }
                    }

                    if (tips.isNotEmpty()) {
                        Surface(
                            modifier = Modifier.fillMaxWidth(),
                            shape = RoundedCornerShape(MaaTheme.style.radii.inner),
                            color = palette.info.container.copy(alpha = 0.45f),
                        ) {
                            Column(
                                modifier = Modifier.padding(MaaDesignTokens.Spacing.sm),
                                verticalArrangement = Arrangement.spacedBy(3.dp),
                            ) {
                                Row(
                                    verticalAlignment = Alignment.CenterVertically,
                                    horizontalArrangement = Arrangement.spacedBy(4.dp),
                                ) {
                                    Icon(
                                        imageVector = Icons.Outlined.Lightbulb,
                                        contentDescription = null,
                                        tint = palette.info.content,
                                        modifier = Modifier.size(14.dp),
                                    )
                                    Text(
                                        text = stringResource(R.string.help_center_tips_label),
                                        style = MaterialTheme.typography.labelSmall,
                                        fontWeight = FontWeight.SemiBold,
                                        color = palette.info.content,
                                    )
                                }
                                tips.forEach { tip ->
                                    Text(
                                        text = "• $tip",
                                        style = MaterialTheme.typography.bodySmall,
                                        color = scheme.onSurface,
                                    )
                                }
                            }
                        }
                    }

                    FlowRow(
                        horizontalArrangement = Arrangement.spacedBy(MaaDesignTokens.Spacing.xs),
                        verticalArrangement = Arrangement.spacedBy(MaaDesignTokens.Spacing.xs),
                    ) {
                        if (actionLabelRes != null) {
                            FilledTonalButton(
                                onClick = onExecuteAction,
                                contentPadding = PaddingValues(horizontal = 12.dp, vertical = 6.dp),
                            ) {
                                Icon(
                                    imageVector = Icons.Outlined.Build,
                                    contentDescription = null,
                                    modifier = Modifier.size(15.dp),
                                )
                                Spacer(Modifier.width(6.dp))
                                Text(
                                    text = stringResource(actionLabelRes),
                                    style = MaterialTheme.typography.labelMedium,
                                )
                            }
                        }
                        MaaOutlinedButton(
                            onClick = onOpenOnlineDoc,
                            contentPadding = PaddingValues(horizontal = 12.dp, vertical = 6.dp),
                        ) {
                            Icon(
                                imageVector = MaaIcons.ExternalLink,
                                contentDescription = null,
                                modifier = Modifier.size(15.dp),
                            )
                            Spacer(Modifier.width(6.dp))
                            Text(
                                text = stringResource(R.string.help_sheet_open_online_doc),
                                style = MaterialTheme.typography.labelMedium,
                            )
                        }
                    }
                }
            }
        }
    }
}

@StringRes
private fun resolveHelpSceneActionLabelRes(actionType: String): Int? = when (actionType.trim().uppercase()) {
    HELP_SCENE_ACTION_OPEN_WIZARD -> R.string.help_center_action_open_wizard
    DiagnosticAction.OPEN_SHIZUKU_AUTH.name -> R.string.help_center_action_shizuku
    DiagnosticAction.SWITCH_BACKEND.name -> R.string.help_center_action_switch_backend
    DiagnosticAction.OPEN_DEVELOPER_SETTINGS.name -> R.string.help_center_action_dev_settings
    DiagnosticAction.OPEN_BATTERY_OPTIMIZATION.name -> R.string.help_center_action_battery
    DiagnosticAction.OPEN_CALIBRATION.name -> R.string.help_center_action_calibration
    DiagnosticAction.JUMP_SETTING_INFERENCE.name -> R.string.help_center_action_inference
    DiagnosticAction.JUMP_SETTING_DISPLAY.name -> R.string.help_center_action_display
    DiagnosticAction.JUMP_TASK_OPTIONS.name -> R.string.help_center_action_task_options
    DiagnosticAction.REVERIFY_RESOURCES.name -> R.string.help_center_action_reverify
    DiagnosticAction.EXPORT_DIAG_BUNDLE.name -> R.string.help_center_action_export_diag
    DiagnosticAction.RETRY_RUN.name -> R.string.help_center_action_retry_run
    // OPEN_OFFICIAL_DOC 已有独立官网按钮，NONE 无需主动作按钮
    else -> null
}

/**
 * 统一搜索点击错误码结果后弹出的独立离线排障卡抽屉：
 * 复用 [HelpIndexRepository.findError] 与编译期强类型 [ObsErrorStrings]，提供离线排查步骤、一键动作与官网深链。
 */
@OptIn(ExperimentalLayoutApi::class)
@Composable
fun ErrorCodeHelpSheet(
    errorCode: String,
    onDismiss: () -> Unit,
    onExecuteAction: (action: DiagnosticAction, actionTarget: String, docSlug: String, isEnglish: Boolean) -> Unit,
) {
    val context = LocalContext.current
    val configuration = LocalConfiguration.current
    val isEnglish = remember(configuration) {
        AppLocales.currentProjectTag().equals("en", ignoreCase = true)
    }
    val helpIndex by produceState<HelpIndexDocument?>(initialValue = null, context) {
        value = withContext(MaaDispatchers.IO) {
            HelpIndexRepository.load(resolveHelpPiRoot(context))
        }
    }
    val entry: HelpErrorEntry? = remember(helpIndex, errorCode) { helpIndex?.findError(errorCode) }
    val obsMeta = remember(errorCode) { ObservabilityErrorCode.lookup(errorCode) }
    val copy = entry?.localized(isEnglish)

    val hintRes = ObsErrorStrings.userHintResOrNull(obsMeta?.userHintKey)
    val hintText = when {
        hintRes != null -> stringResource(hintRes)
        !copy?.hint.isNullOrBlank() -> copy.hint
        else -> stringResource(R.string.help_error_fallback_hint)
    }
    val causeText = copy?.cause?.takeIf { it.isNotBlank() && it != hintText }
    val steps = copy?.steps.orEmpty().filter(String::isNotBlank)
    val resolvedAction = entry?.resolvedAction() ?: ObsErrorStrings.actionForErrorCode(errorCode)
    val actionTarget = entry?.actionTarget?.takeIf(String::isNotBlank)
        ?: ObsErrorStrings.actionTargetForErrorCode(errorCode)
    val docSlug = entry?.docSlug?.takeIf(String::isNotBlank)
        ?: ObsErrorStrings.docSlugForErrorCode(errorCode)
    val actionRes = ObsErrorStrings.nextActionResOrNull(obsMeta?.nextActionKey)
    val actionLabel = when {
        actionRes != null -> stringResource(actionRes)
        !copy?.nextActionLabel.isNullOrBlank() -> copy.nextActionLabel
        else -> resolveHelpSceneActionLabelRes(resolvedAction.name)?.let { stringResource(it) }.orEmpty()
    }
    val showPrimaryAction = resolvedAction != DiagnosticAction.NONE &&
        resolvedAction != DiagnosticAction.OPEN_OFFICIAL_DOC &&
        actionLabel.isNotBlank()

    val scheme = MaterialTheme.colorScheme
    val palette = MaaTheme.palette

    MaaModalSheet(onDismiss = onDismiss) { sheetModifier ->
        Column(
            modifier = sheetModifier,
            verticalArrangement = Arrangement.spacedBy(MaaDesignTokens.Spacing.sm),
        ) {
            MaaSheetHeader(
                title = copy?.title?.takeIf(String::isNotBlank)
                    ?: stringResource(R.string.help_error_sheet_title_fmt, errorCode),
                onClose = onDismiss,
            )

            Surface(
                shape = RoundedCornerShape(MaaTheme.style.radii.inner),
                color = scheme.errorContainer,
            ) {
                Text(
                    text = errorCode,
                    style = MaterialTheme.typography.labelMedium.copy(fontFamily = FontFamily.Monospace),
                    color = scheme.onErrorContainer,
                    modifier = Modifier.padding(horizontal = 10.dp, vertical = 4.dp),
                )
            }

            Column(
                modifier = Modifier
                    .weight(1f)
                    .fillMaxWidth()
                    .verticalScroll(rememberScrollState()),
                verticalArrangement = Arrangement.spacedBy(MaaDesignTokens.Spacing.sm),
            ) {
                Surface(
                    modifier = Modifier.fillMaxWidth(),
                    shape = RoundedCornerShape(MaaTheme.style.radii.card),
                    color = scheme.surfaceContainerHigh,
                ) {
                    Text(
                        text = hintText,
                        style = MaterialTheme.typography.bodyMedium,
                        color = scheme.onSurface,
                        modifier = Modifier.padding(MaaDesignTokens.Spacing.md),
                    )
                }

                if (causeText != null) {
                    Surface(
                        modifier = Modifier.fillMaxWidth(),
                        shape = RoundedCornerShape(MaaTheme.style.radii.card),
                        color = scheme.surface,
                        border = BorderStroke(MaaDesignTokens.Separator.thickness, scheme.outlineVariant),
                    ) {
                        Column(
                            modifier = Modifier.padding(MaaDesignTokens.Spacing.md),
                            verticalArrangement = Arrangement.spacedBy(4.dp),
                        ) {
                            Text(
                                text = stringResource(R.string.diag_error_cause_label),
                                style = MaterialTheme.typography.labelMedium,
                                fontWeight = FontWeight.SemiBold,
                                color = scheme.onSurfaceVariant,
                            )
                            Text(
                                text = causeText,
                                style = MaterialTheme.typography.bodySmall,
                                color = scheme.onSurface,
                            )
                        }
                    }
                }

                if (steps.isNotEmpty()) {
                    Surface(
                        modifier = Modifier.fillMaxWidth(),
                        shape = RoundedCornerShape(MaaTheme.style.radii.card),
                        color = palette.warning.container.copy(alpha = 0.35f),
                        border = BorderStroke(MaaDesignTokens.Separator.thickness, scheme.outlineVariant),
                    ) {
                        Column(
                            modifier = Modifier.padding(MaaDesignTokens.Spacing.md),
                            verticalArrangement = Arrangement.spacedBy(6.dp),
                        ) {
                            Text(
                                text = stringResource(R.string.diag_error_steps_label),
                                style = MaterialTheme.typography.labelMedium,
                                fontWeight = FontWeight.SemiBold,
                                color = scheme.primary,
                            )
                            steps.forEachIndexed { idx, step ->
                                Text(
                                    text = "${idx + 1}. $step",
                                    style = MaterialTheme.typography.bodyMedium,
                                    color = scheme.onSurface,
                                )
                            }
                        }
                    }
                }
            }

            HorizontalDivider(
                thickness = MaaDesignTokens.Separator.thickness,
                color = scheme.outlineVariant,
            )

            FlowRow(
                modifier = Modifier
                    .fillMaxWidth()
                    .padding(top = MaaDesignTokens.Spacing.xs, bottom = MaaDesignTokens.Spacing.md),
                horizontalArrangement = Arrangement.spacedBy(MaaDesignTokens.Spacing.sm),
                verticalArrangement = Arrangement.spacedBy(MaaDesignTokens.Spacing.xs),
            ) {
                if (showPrimaryAction) {
                    MaaButton(
                        onClick = {
                            onDismiss()
                            onExecuteAction(resolvedAction, actionTarget, docSlug, isEnglish)
                        },
                    ) {
                        Icon(
                            imageVector = Icons.Outlined.Build,
                            contentDescription = null,
                            modifier = Modifier.size(16.dp),
                        )
                        Spacer(Modifier.width(6.dp))
                        Text(actionLabel)
                    }
                }
                MaaOutlinedButton(
                    onClick = {
                        openTrustedOfficialDocUrl(
                            context = context,
                            url = ObsErrorStrings.buildOfficialDocUrl(
                                docSlug = docSlug,
                                errorCode = errorCode,
                                isEnglish = isEnglish,
                            ),
                        )
                    },
                ) {
                    Icon(
                        imageVector = MaaIcons.ExternalLink,
                        contentDescription = null,
                        modifier = Modifier.size(16.dp),
                    )
                    Spacer(Modifier.width(6.dp))
                    Text(stringResource(R.string.diag_open_official_doc))
                }
            }
        }
    }
}
