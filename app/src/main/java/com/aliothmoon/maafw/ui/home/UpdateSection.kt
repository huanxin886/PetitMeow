package com.aliothmoon.maafw.ui.home

import android.content.Intent
import android.widget.Toast
import androidx.compose.animation.AnimatedVisibility
import androidx.compose.animation.expandVertically
import androidx.compose.animation.fadeIn
import androidx.compose.animation.fadeOut
import androidx.compose.animation.shrinkVertically
import androidx.compose.foundation.background
import androidx.compose.foundation.border
import androidx.compose.foundation.clickable
import androidx.compose.foundation.layout.Arrangement
import androidx.compose.foundation.layout.Box
import androidx.compose.foundation.layout.Column
import androidx.compose.foundation.layout.ExperimentalLayoutApi
import androidx.compose.foundation.layout.FlowRow
import androidx.compose.foundation.layout.Row
import androidx.compose.foundation.layout.Spacer
import androidx.compose.foundation.layout.fillMaxWidth
import androidx.compose.foundation.layout.padding
import androidx.compose.foundation.layout.size
import androidx.compose.foundation.selection.selectable
import androidx.compose.foundation.selection.selectableGroup
import androidx.compose.foundation.shape.CircleShape
import androidx.compose.foundation.shape.RoundedCornerShape
import androidx.compose.foundation.text.KeyboardOptions
import androidx.compose.material.icons.Icons
import androidx.compose.material.icons.outlined.Close
import androidx.compose.material.icons.outlined.Visibility
import androidx.compose.material.icons.outlined.VisibilityOff
import androidx.compose.material3.CircularProgressIndicator
import androidx.compose.material3.HorizontalDivider
import androidx.compose.material3.Icon
import androidx.compose.material3.IconButton
import androidx.compose.material3.LinearProgressIndicator
import androidx.compose.material3.MaterialTheme
import androidx.compose.material3.Text
import androidx.compose.runtime.Composable
import androidx.compose.runtime.LaunchedEffect
import androidx.compose.runtime.getValue
import androidx.compose.runtime.mutableIntStateOf
import androidx.compose.runtime.mutableStateOf
import androidx.compose.runtime.remember
import androidx.compose.runtime.rememberCoroutineScope
import androidx.compose.runtime.saveable.rememberSaveable
import androidx.compose.runtime.setValue
import androidx.compose.ui.Alignment
import androidx.compose.ui.Modifier
import androidx.compose.ui.draw.alpha
import androidx.compose.ui.draw.clip
import androidx.compose.ui.platform.LocalContext
import androidx.compose.ui.res.pluralStringResource
import androidx.compose.ui.res.stringResource
import androidx.compose.ui.semantics.Role
import androidx.compose.ui.semantics.clearAndSetSemantics
import androidx.compose.ui.semantics.contentDescription
import androidx.compose.ui.semantics.semantics
import androidx.compose.ui.text.font.FontWeight
import androidx.compose.ui.text.input.KeyboardType
import androidx.compose.ui.text.input.PasswordVisualTransformation
import androidx.compose.ui.text.input.VisualTransformation
import androidx.compose.ui.text.style.TextAlign
import androidx.compose.ui.text.style.TextOverflow
import androidx.compose.ui.unit.dp
import androidx.compose.ui.unit.sp
import androidx.core.net.toUri
import com.aliothmoon.maafw.BuildConfig
import com.aliothmoon.maafw.R
import com.aliothmoon.maafw.i18n.asString
import com.aliothmoon.maafw.project.HotfixOverlayManager
import com.aliothmoon.maafw.project.ProjectState
import com.aliothmoon.maafw.runner.isBusy
import com.aliothmoon.maafw.session.SessionIntent
import com.aliothmoon.maafw.session.SessionUiState
import com.aliothmoon.maafw.settings.CDK_EXPIRY_WARNING_DAYS
import com.aliothmoon.maafw.settings.CdkStatus
import com.aliothmoon.maafw.settings.SettingsIntent
import com.aliothmoon.maafw.settings.UpdatePanelState
import com.aliothmoon.maafw.settings.cdkDaysLeft
import com.aliothmoon.maafw.settings.search.SettingAnchors
import com.aliothmoon.maafw.theme.MaaDesignTokens
import com.aliothmoon.maafw.theme.MaaIcons
import com.aliothmoon.maafw.theme.MaaTheme
import com.aliothmoon.maafw.ui.components.ITextFieldWithFocus
import com.aliothmoon.maafw.ui.components.LocalCardRowBleed
import com.aliothmoon.maafw.ui.components.MaaChoiceChip
import com.aliothmoon.maafw.ui.components.horizontalBleed
import com.aliothmoon.maafw.ui.components.updateSourceLabel
import com.aliothmoon.maafw.ui.settings.ResourceManagerDialog
import com.aliothmoon.maafw.ui.settings.search.SettingSearchTarget
import com.aliothmoon.maafw.ui.settings.search.anchorRevealToken
import com.aliothmoon.maafw.update.CdkVerification
import com.aliothmoon.maafw.update.HotfixUpdateService
import com.aliothmoon.maafw.update.ModelHotfixUpdateService
import com.aliothmoon.maafw.update.UpdateChannel
import com.aliothmoon.maafw.update.UpdateCheckFailure
import com.aliothmoon.maafw.update.UpdateSource
import com.aliothmoon.maafw.update.formatSpeed
import kotlinx.coroutines.Dispatchers
import kotlinx.coroutines.launch
import kotlinx.coroutines.withContext
import org.koin.compose.koinInject
import timber.log.Timber
import java.util.Locale

/** source 让 MirrorChyan 认出访问来自本应用 */
private const val MIRRORCHYAN_SITE = "https://mirrorchyan.com/?source=PetitMeow"

/** GitHub 官方 Fine-grained PAT 创建页（默认仅公开仓库只读，无需额外权限） */
private const val GITHUB_PAT_CREATE_URL = "https://github.com/settings/personal-access-tokens/new"

private val RESOURCE_TOKEN_SPLIT_REGEX = Regex("""[^a-z0-9]+""")
private val ENGLISH_TOKEN_REGEX = Regex("""^(?:en|eng|english|enus|engb|enintl|englobal|en\d+p?)$""")
private val CHINESE_OR_DEFAULT_TOKENS = setOf(
    "default",
    "zh",
    "zhcn",
    "zhtw",
    "zhhans",
    "zhhant",
    "cn",
    "chs",
    "cht",
    "chinese",
)
private val OTHER_LOCALE_TOKENS = setOf(
    "jp",
    "ja",
    "jpn",
    "japanese",
    "ko",
    "kr",
    "kor",
    "korean",
)

private enum class BuiltinResourceDotState {
    Unchecked,
    UpToDate,
    UpdatesAvailable,
}

/**
 * 将首页「内置资源」展示文本压缩为紧凑语言短码（如 `ZH · 0.3.11-beta.1` / `ZH 1080P · 2026-12-22` / `EN · 0.3.11`），
 * 避免长标签挤占单行概览空间；未命中明确中/英文标记的自定义资源保留原名/标签，不误标为 `ZH`。
 */
internal fun formatCompactBuiltinResourceSummary(
    resourceName: String?,
    resourceLabel: String?,
    effectiveVersion: String?,
    zhShort: String,
    enShort: String,
    fallback: String,
): String {
    val normalizedName = resourceName?.trim()?.takeIf { it.isNotEmpty() }
    val normalizedLabel = resourceLabel?.trim()?.takeIf { it.isNotEmpty() }
    val normalizedVersion = effectiveVersion?.trim()?.takeIf { it.isNotEmpty() }

    if (normalizedName == null && normalizedLabel == null) {
        return normalizedVersion ?: fallback
    }

    val combinedLower = listOfNotNull(normalizedName, normalizedLabel)
        .joinToString(" ")
        .lowercase(Locale.ROOT)
    val tokens = RESOURCE_TOKEN_SPLIT_REGEX.split(combinedLower).filter { it.isNotEmpty() }
    val is1080p = tokens.any { it == "1080p" || it == "1080" } || combinedLower.contains("1080p")
    val isEnglish = tokens.any { ENGLISH_TOKEN_REGEX.matches(it) }
    val isOtherExplicitLocale = tokens.any { it in OTHER_LOCALE_TOKENS }
    val hasHanzi = normalizedLabel?.any { ch ->
        ch.code in 0x4E00..0x9FFF || ch.code in 0x3400..0x4DBF
    } == true
    val hasJapaneseKana = normalizedLabel?.any { ch ->
        ch.code in 0x3040..0x30FF
    } == true
    val isChineseOrDefault = !isEnglish && !isOtherExplicitLocale && (
        tokens.any { it in CHINESE_OR_DEFAULT_TOKENS } || (hasHanzi && !hasJapaneseKana)
        )

    val shortTag = when {
        isEnglish -> if (is1080p) "$enShort 1080P" else enShort
        isChineseOrDefault -> if (is1080p) "$zhShort 1080P" else zhShort
        else -> normalizedLabel ?: normalizedName ?: fallback
    }

    return if (normalizedVersion != null) {
        "$shortTag · $normalizedVersion"
    } else {
        shortTag
    }
}

/** 概览行左侧标签：颜色与 MaaInfoRow 对齐，Arc 风格下退为 onSurfaceVariant 保持平账层次 */
@Composable
private fun UpdateRowLabel(text: String) {
    Text(
        text = text,
        style = MaterialTheme.typography.bodyMedium,
        color = if (MaaTheme.style.isArcFlatLedger) {
            MaterialTheme.colorScheme.onSurfaceVariant
        } else {
            MaterialTheme.colorScheme.onSurface
        },
    )
}

@Composable
private fun OverviewSectionDivider() {
    HorizontalDivider(
        thickness = MaaDesignTokens.Separator.thickness,
        color = MaterialTheme.colorScheme.outlineVariant.copy(alpha = 0.55f),
    )
}

/**
 * 顶部概览卡内的统一更新与内置资源区块（无独立卡片外框）：
 * - 分隔线后依次展示：App 版本 + 检查更新、内置资源 + 检查更新、分隔线、更新通道、更新源（附双蓝色 `!` 说明钮）与 CDK。
 * - 启动自检与自动下载策略留在设置页。
 */
@OptIn(ExperimentalLayoutApi::class)
@Composable
internal fun UpdateSection(
    state: SessionUiState,
    onIntent: (SessionIntent) -> Unit,
    update: UpdatePanelState,
    onSettingsIntent: (SettingsIntent) -> Unit,
) {
    val context = LocalContext.current
    val scope = rememberCoroutineScope()
    val hotfixUpdateService: HotfixUpdateService = koinInject()
    val modelUpdateService: ModelHotfixUpdateService = koinInject()

    val settingsEnabled = !update.downloading
    var githubInfoVisible by remember { mutableStateOf(false) }
    var mirrorInfoVisible by remember { mutableStateOf(false) }
    var showResourceManager by remember { mutableStateOf(false) }
    var checkingResources by remember { mutableStateOf(false) }
    var resourceDotState by remember { mutableStateOf(BuiltinResourceDotState.Unchecked) }
    var resourceRefreshKey by remember { mutableIntStateOf(0) }
    var installedHotfixVersion by remember { mutableStateOf<String?>(null) }

    LaunchedEffect(resourceRefreshKey, state.projectState) {
        installedHotfixVersion = withContext(Dispatchers.IO) {
            runCatching { HotfixOverlayManager.readInstalledMeta()?.hotfixVersion }.getOrNull()
        }
    }

    val resourceRevealToken = anchorRevealToken(SettingAnchors.RESOURCE)
    LaunchedEffect(resourceRevealToken) {
        if (resourceRevealToken != null) {
            showResourceManager = true
        }
    }

    val readyDef = (state.projectState as? ProjectState.Ready)?.definition
    val projectVersion = readyDef?.version?.trim()?.takeIf { it.isNotEmpty() }
    val effectiveResourceVersion = installedHotfixVersion?.trim()?.takeIf { it.isNotEmpty() } ?: projectVersion
    val resourceSummary = formatCompactBuiltinResourceSummary(
        resourceName = state.environment?.resource?.name,
        resourceLabel = state.environment?.resource?.label,
        effectiveVersion = effectiveResourceVersion,
        zhShort = stringResource(R.string.home_resource_lang_zh),
        enShort = stringResource(R.string.home_resource_lang_en),
        fallback = stringResource(R.string.resmgr_source_bundled),
    )
    val resourceDotColor = when (resourceDotState) {
        BuiltinResourceDotState.UpdatesAvailable -> MaaTheme.palette.warning.content
        BuiltinResourceDotState.UpToDate -> MaaTheme.palette.success.content
        BuiltinResourceDotState.Unchecked -> MaaTheme.palette.warning.content.copy(alpha = 0.7f)
    }
    val githubRepository = readyDef?.metadata?.githubRepository ?: state.projectMetadata.githubRepository
    val mirrorchyanRid = BuildConfig.MAFW_MIRRORCHYAN_RID.trim().ifEmpty {
        state.projectMetadata.mirrorchyanRid.orEmpty()
    }

    fun triggerResourceCheck() {
        if (checkingResources) return
        checkingResources = true
        scope.launch {
            try {
                when (
                    val outcome = checkHomeBuiltinResourceUpdates(
                        hotfixUpdateService = hotfixUpdateService,
                        modelUpdateService = modelUpdateService,
                        projectVersion = projectVersion,
                        githubRepository = githubRepository,
                        channel = update.channel,
                    )
                ) {
                    is BuiltinResourceCheckOutcome.UpdatesAvailable -> {
                        resourceDotState = BuiltinResourceDotState.UpdatesAvailable
                        Toast.makeText(
                            context,
                            context.getString(R.string.home_resource_check_updates_available, outcome.count),
                            Toast.LENGTH_SHORT,
                        ).show()
                        showResourceManager = true
                    }

                    BuiltinResourceCheckOutcome.UpToDate -> {
                        resourceDotState = BuiltinResourceDotState.UpToDate
                        Toast.makeText(
                            context,
                            R.string.home_resource_check_up_to_date,
                            Toast.LENGTH_SHORT,
                        ).show()
                    }

                    is BuiltinResourceCheckOutcome.Failed -> {
                        Toast.makeText(
                            context,
                            formatBuiltinResourceCheckFailure(context, outcome),
                            Toast.LENGTH_LONG,
                        ).show()
                    }
                }
            } finally {
                checkingResources = false
            }
        }
    }

    OverviewSectionDivider()

    // Row 3: App 版本 + 右侧蓝色检查更新
    Row(
        modifier = Modifier.fillMaxWidth(),
        verticalAlignment = Alignment.CenterVertically,
        horizontalArrangement = Arrangement.spacedBy(MaaDesignTokens.Spacing.sm),
    ) {
        UpdateRowLabel(stringResource(R.string.settings_version_of, "App"))
        Text(
            text = BuildConfig.VERSION_NAME,
            style = MaterialTheme.typography.bodyMedium.copy(fontFeatureSettings = "tnum"),
            color = MaterialTheme.colorScheme.onSurfaceVariant,
            textAlign = TextAlign.End,
            maxLines = 1,
            overflow = TextOverflow.Ellipsis,
            modifier = Modifier.weight(1f),
        )
        InlineCheckUpdateAction(
            checking = update.checking,
            enabled = !update.downloading && !update.checking,
            onClick = { onSettingsIntent(SettingsIntent.CheckUpdate) },
        )
    }

    UpdateStatus(update)
    if (update.downloading) {
        DownloadProgressRow(update, onSettingsIntent)
    }

    // Row 4: 内置资源（可点进统一资源管理弹窗） + 右侧蓝色检查更新
    SettingSearchTarget(SettingAnchors.RESOURCE) {
        Row(
            modifier = Modifier.fillMaxWidth(),
            verticalAlignment = Alignment.CenterVertically,
            horizontalArrangement = Arrangement.spacedBy(MaaDesignTokens.Spacing.sm),
        ) {
            UpdateRowLabel(stringResource(R.string.home_builtin_resources))
            Row(
                modifier = Modifier
                    .weight(1f)
                    .clip(RoundedCornerShape(MaaTheme.style.radii.button))
                    .clickable(role = Role.Button) { showResourceManager = true }
                    .padding(
                        horizontal = MaaDesignTokens.Spacing.xs,
                        vertical = MaaDesignTokens.Spacing.xxs,
                    ),
                horizontalArrangement = Arrangement.spacedBy(5.dp, Alignment.End),
                verticalAlignment = Alignment.CenterVertically,
            ) {
                Box(
                    modifier = Modifier
                        .size(6.dp)
                        .clip(CircleShape)
                        .background(resourceDotColor),
                )
                Text(
                    text = resourceSummary,
                    style = MaterialTheme.typography.bodyMedium.copy(fontFeatureSettings = "tnum"),
                    color = MaterialTheme.colorScheme.onSurface,
                    textAlign = TextAlign.End,
                    maxLines = 1,
                    overflow = TextOverflow.Ellipsis,
                    modifier = Modifier.weight(1f, fill = false),
                )
                Icon(
                    imageVector = MaaIcons.ChevronRight,
                    contentDescription = null,
                    tint = MaterialTheme.colorScheme.onSurfaceVariant,
                    modifier = Modifier.size(MaaDesignTokens.IconSize.sm),
                )
            }
            InlineCheckUpdateAction(
                checking = checkingResources,
                enabled = !checkingResources,
                onClick = ::triggerResourceCheck,
            )
        }
    }

    OverviewSectionDivider()

    // Row 5: 更新通道（正式版 / 公测版）
    Row(
        modifier = Modifier.fillMaxWidth(),
        verticalAlignment = Alignment.CenterVertically,
        horizontalArrangement = Arrangement.spacedBy(MaaDesignTokens.Spacing.xs),
    ) {
        UpdateRowLabel(stringResource(R.string.home_update_channel))
        Spacer(Modifier.weight(1f))
        listOf(
            UpdateChannel.STABLE to stringResource(R.string.settings_update_channel_stable),
            UpdateChannel.BETA to stringResource(R.string.settings_update_channel_beta),
        ).forEach { (channel, label) ->
            MaaChoiceChip(
                label = label,
                selected = update.channel == channel,
                enabled = settingsEnabled,
                role = Role.RadioButton,
                onClick = { onSettingsIntent(SettingsIntent.SetUpdateChannel(channel)) },
            )
        }
    }

    // Row 6: 更新源（GitHub + 蓝色 ! / Mirror酱 + 蓝色 !）
    val selectedSource =
        if (update.updateSource == UpdateSource.MIRRORCHYAN && !update.mirrorchyanAvailable) {
            UpdateSource.GITHUB
        } else {
            update.updateSource
        }
    Row(
        modifier = Modifier.fillMaxWidth(),
        verticalAlignment = Alignment.CenterVertically,
        horizontalArrangement = Arrangement.spacedBy(MaaDesignTokens.Spacing.sm),
    ) {
        UpdateRowLabel(stringResource(R.string.settings_update_source))
        FlowRow(
            modifier = Modifier
                .weight(1f)
                .selectableGroup(),
            horizontalArrangement = Arrangement.spacedBy(MaaDesignTokens.Spacing.md, Alignment.End),
            verticalArrangement = Arrangement.spacedBy(MaaDesignTokens.Spacing.xs),
        ) {
            UpdateSourceOptionWithInfo(
                source = UpdateSource.GITHUB,
                selected = selectedSource == UpdateSource.GITHUB,
                enabled = settingsEnabled,
                infoContentDescription = stringResource(R.string.home_about_github_title),
                onSelect = { onSettingsIntent(SettingsIntent.SetUpdateSource(UpdateSource.GITHUB)) },
                onInfoClick = { githubInfoVisible = true },
            )
            UpdateSourceOptionWithInfo(
                source = UpdateSource.MIRRORCHYAN,
                selected = selectedSource == UpdateSource.MIRRORCHYAN,
                enabled = settingsEnabled && update.mirrorchyanAvailable,
                infoContentDescription = stringResource(R.string.home_about_mirror_title),
                onSelect = { onSettingsIntent(SettingsIntent.SetUpdateSource(UpdateSource.MIRRORCHYAN)) },
                onInfoClick = { mirrorInfoVisible = true },
            )
        }
    }

    if (!update.mirrorchyanAvailable) {
        Text(
            text = stringResource(R.string.settings_update_source_mirror_unavailable),
            style = MaterialTheme.typography.bodySmall,
            color = MaterialTheme.colorScheme.onSurfaceVariant,
        )
    }
    if (selectedSource == UpdateSource.MIRRORCHYAN) {
        CdkInputBlock(update, settingsEnabled, onSettingsIntent)
    } else {
        GitHubTokenInputBlock(update, settingsEnabled, onSettingsIntent)
    }

    if (githubInfoVisible) {
        GitHubInfoDialog(
            channel = update.channel,
            repository = githubRepository,
            onDismiss = { githubInfoVisible = false },
        )
    }
    if (mirrorInfoVisible) {
        MirrorChyanInfoDialog(
            channel = update.channel,
            rid = mirrorchyanRid,
            onDismiss = { mirrorInfoVisible = false },
        )
    }
    if (showResourceManager) {
        ResourceManagerDialog(
            locked = state.runner.phase.isBusy,
            onRestoreFullBundled = { onIntent(SessionIntent.ReinstallPi) },
            resources = state.environment?.resourceCandidates.orEmpty(),
            selectedResourceName = state.environment?.resource?.name,
            onSelectResource = { onIntent(SessionIntent.SelectResource(it)) },
            onReportChanged = {
                resourceRefreshKey++
                onSettingsIntent(SettingsIntent.RefreshAiModelVariants)
                onSettingsIntent(SettingsIntent.RefreshDeviceConfigReport)
            },
            onDismiss = {
                showResourceManager = false
                resourceRefreshKey++
                onSettingsIntent(SettingsIntent.RefreshAiModelVariants)
                onSettingsIntent(SettingsIntent.RefreshDeviceConfigReport)
            },
        )
    }
}

/** 行尾蓝色「检查更新」操作：避免 TextButton 40dp 最小高把紧凑概览行撑散 */
@Composable
private fun InlineCheckUpdateAction(
    checking: Boolean,
    enabled: Boolean,
    onClick: () -> Unit,
) {
    val primary = MaterialTheme.colorScheme.primary
    Row(
        modifier = Modifier
            .alpha(if (enabled || checking) 1f else 0.45f)
            .clip(RoundedCornerShape(MaaTheme.style.radii.button))
            .clickable(enabled = enabled, role = Role.Button, onClick = onClick)
            .padding(
                horizontal = MaaDesignTokens.Spacing.xs,
                vertical = MaaDesignTokens.Spacing.xxs,
            ),
        verticalAlignment = Alignment.CenterVertically,
        horizontalArrangement = Arrangement.spacedBy(MaaDesignTokens.Spacing.xs),
    ) {
        if (checking) {
            CircularProgressIndicator(
                modifier = Modifier.size(14.dp),
                strokeWidth = MaaDesignTokens.Border.spinner,
                color = primary,
            )
            Text(
                text = stringResource(R.string.settings_update_checking),
                style = MaterialTheme.typography.bodySmall,
                fontWeight = FontWeight.Medium,
                color = primary,
            )
        } else {
            Text(
                text = stringResource(R.string.home_check_update),
                style = MaterialTheme.typography.bodySmall,
                fontWeight = FontWeight.Medium,
                color = primary,
            )
        }
    }
}

@Composable
private fun UpdateSourceOptionWithInfo(
    source: UpdateSource,
    selected: Boolean,
    enabled: Boolean,
    infoContentDescription: String,
    onSelect: () -> Unit,
    onInfoClick: () -> Unit,
) {
    val primary = MaterialTheme.colorScheme.primary
    val unselectedRing = MaterialTheme.colorScheme.onSurfaceVariant.copy(alpha = 0.75f)
    Row(
        verticalAlignment = Alignment.CenterVertically,
        horizontalArrangement = Arrangement.spacedBy(2.dp),
    ) {
        Row(
            modifier = Modifier
                .alpha(if (enabled) 1f else 0.45f)
                .clip(RoundedCornerShape(MaaTheme.style.radii.button))
                .selectable(
                    selected = selected,
                    enabled = enabled,
                    role = Role.RadioButton,
                    onClick = onSelect,
                )
                .padding(
                    horizontal = MaaDesignTokens.Spacing.xs,
                    vertical = MaaDesignTokens.Spacing.xxs,
                ),
            verticalAlignment = Alignment.CenterVertically,
            horizontalArrangement = Arrangement.spacedBy(6.dp),
        ) {
            Box(
                modifier = Modifier
                    .size(14.dp)
                    .clip(CircleShape)
                    .border(
                        width = 1.5.dp,
                        color = if (selected) primary else unselectedRing,
                        shape = CircleShape,
                    ),
                contentAlignment = Alignment.Center,
            ) {
                if (selected) {
                    Box(
                        modifier = Modifier
                            .size(7.dp)
                            .clip(CircleShape)
                            .background(primary),
                    )
                }
            }
            Text(
                text = source.updateSourceLabel(),
                style = MaterialTheme.typography.bodySmall,
                fontWeight = if (selected) FontWeight.Medium else FontWeight.Normal,
                color = if (selected) {
                    MaterialTheme.colorScheme.onSurface
                } else {
                    MaterialTheme.colorScheme.onSurfaceVariant
                },
                maxLines = 1,
            )
        }
        SourceInfoBadgeButton(
            contentDescription = infoContentDescription,
            onClick = onInfoClick,
        )
    }
}

/**
 * 更新源旁的空心细描边蓝色 `!` 说明按钮：视觉圆径 15dp、透明底 + 主色细描边，
 * 外层留 24dp 圆形点按热区兼顾可触达性与单排紧凑布局。
 */
@Composable
private fun SourceInfoBadgeButton(
    contentDescription: String,
    onClick: () -> Unit,
) {
    val primary = MaterialTheme.colorScheme.primary
    Box(
        modifier = Modifier
            .size(24.dp)
            .clip(CircleShape)
            .clickable(
                role = Role.Button,
                onClick = onClick,
            )
            .semantics { this.contentDescription = contentDescription },
        contentAlignment = Alignment.Center,
    ) {
        Box(
            modifier = Modifier
                .size(15.dp)
                .clip(CircleShape)
                .border(
                    width = 1.dp,
                    color = primary,
                    shape = CircleShape,
                ),
            contentAlignment = Alignment.Center,
        ) {
            Text(
                text = "!",
                style = MaterialTheme.typography.labelSmall.copy(
                    fontSize = 10.sp,
                    lineHeight = 10.sp,
                    fontWeight = FontWeight.Bold,
                ),
                color = primary,
                modifier = Modifier.clearAndSetSemantics {},
            )
        }
    }
}

/**
 * 对齐 MaaMeow 的 CdkInputField：常驻标题行兼折叠开关。
 * 填过之后默认收起——输入框尾部的清除键太容易误触；用户手动展开后以其选择为准
 */
@Composable
private fun CdkInputBlock(
    update: UpdatePanelState,
    settingsEnabled: Boolean,
    onSettingsIntent: (SettingsIntent) -> Unit,
) {
    val context = LocalContext.current
    var cdkVisible by remember { mutableStateOf(false) }
    // 进页验一次已填的 CDK；到期时间不落盘，每次进来现查
    LaunchedEffect(Unit) { onSettingsIntent(SettingsIntent.VerifyCdk) }
    var userExpanded by rememberSaveable { mutableStateOf<Boolean?>(null) }
    val expanded = userExpanded ?: update.mirrorchyanCdk.isEmpty()
    val toggleLabel = stringResource(
        if (expanded) R.string.common_collapse_action else R.string.common_expand_action,
    )
    // 卡里的通栏行：外扩到卡边再补回内边距，按下高亮铺满卡片宽度
    val bleed = LocalCardRowBleed.current
    Row(
        modifier = Modifier
            .fillMaxWidth()
            .horizontalBleed(bleed)
            .clickable(role = Role.Button, onClickLabel = toggleLabel) {
                // 收起时把明文一并藏回去
                if (expanded) cdkVisible = false
                userExpanded = !expanded
            }
            .padding(horizontal = bleed),
        horizontalArrangement = Arrangement.spacedBy(MaaDesignTokens.Spacing.xs),
        verticalAlignment = Alignment.CenterVertically,
    ) {
        UpdateRowLabel(stringResource(R.string.settings_update_mirror_cdk))
        Spacer(Modifier.weight(1f))
        // 收起时才提示填没填，展开后输入框自己会说；贴着箭头放，对齐 MaaMeow
        if (!expanded) {
            Text(
                text = stringResource(
                    if (update.mirrorchyanCdk.isEmpty()) R.string.settings_update_cdk_unset
                    else R.string.settings_update_cdk_saved,
                ),
                style = MaterialTheme.typography.bodySmall,
                color = MaterialTheme.colorScheme.onSurfaceVariant,
            )
        }
        Icon(
            imageVector = if (expanded) MaaIcons.ChevronUp else MaaIcons.ChevronDown,
            contentDescription = toggleLabel,
            tint = MaterialTheme.colorScheme.onSurfaceVariant,
            modifier = Modifier.size(MaaDesignTokens.IconSize.md),
        )
    }
    AnimatedVisibility(
        visible = expanded,
        enter = expandVertically(expandFrom = Alignment.Top) + fadeIn(),
        exit = shrinkVertically(shrinkTowards = Alignment.Top) + fadeOut(),
    ) {
        ITextFieldWithFocus(
            value = update.mirrorchyanCdk,
            onValueChange = { onSettingsIntent(SettingsIntent.SetMirrorchyanCdk(it)) },
            onFocusLost = {},
            enabled = settingsEnabled,
            placeholder = stringResource(R.string.settings_update_cdk_placeholder),
            keyboardOptions = KeyboardOptions(keyboardType = KeyboardType.Password),
            visualTransformation = if (cdkVisible) VisualTransformation.None else PasswordVisualTransformation(),
            trailingIcon = {
                Row {
                    if (update.mirrorchyanCdk.isNotEmpty()) {
                        IconButton(
                            enabled = settingsEnabled,
                            onClick = { onSettingsIntent(SettingsIntent.SetMirrorchyanCdk("")) },
                        ) {
                            Icon(
                                imageVector = Icons.Outlined.Close,
                                contentDescription = stringResource(R.string.settings_update_cdk_clear),
                            )
                        }
                    }
                    IconButton(onClick = { cdkVisible = !cdkVisible }) {
                        Icon(
                            imageVector = if (cdkVisible) Icons.Outlined.VisibilityOff else Icons.Outlined.Visibility,
                            contentDescription = stringResource(
                                if (cdkVisible) R.string.settings_update_cdk_hide
                                else R.string.settings_update_cdk_show,
                            ),
                        )
                    }
                }
            },
        )
    }
    // 收起时也显示：剩几天到期正是收起态要看的
    CdkStatusLine(update.cdkStatus)
    // 订阅入口单独一行放输入框下面；收起时也保留——没 CDK 的人往往停在收起态；
    // 不用 TextButton，它的 40dp 最小高度会把这行撑得太高
    Text(
        text = stringResource(R.string.settings_update_cdk_subscribe),
        style = MaterialTheme.typography.bodySmall,
        color = MaterialTheme.colorScheme.primary,
        modifier = Modifier
            .clip(RoundedCornerShape(MaaTheme.style.radii.button))
            .clickable(role = Role.Button) {
                val intent = Intent(Intent.ACTION_VIEW, MIRRORCHYAN_SITE.toUri())
                    .addFlags(Intent.FLAG_ACTIVITY_NEW_TASK)
                runCatching { context.startActivity(intent) }
                    .onFailure { Timber.w(it, "No activity handles the MirrorChyan link") }
            },
    )
}

/**
 * 可选 GitHub Token 折叠输入块：默认收起，不填完全不影响匿名更新；
 * 展开后支持密码掩码输入、一键清空与跳转 GitHub 官方创建只读 Token 页面。
 */
@Composable
private fun GitHubTokenInputBlock(
    update: UpdatePanelState,
    settingsEnabled: Boolean,
    onSettingsIntent: (SettingsIntent) -> Unit,
) {
    val context = LocalContext.current
    var tokenVisible by remember { mutableStateOf(false) }
    // Token 属于纯可选项：始终默认收起，不打扰直接匿名更新的用户
    var expanded by rememberSaveable { mutableStateOf(false) }
    val toggleLabel = stringResource(
        if (expanded) R.string.common_collapse_action else R.string.common_expand_action,
    )
    val bleed = LocalCardRowBleed.current
    Row(
        modifier = Modifier
            .fillMaxWidth()
            .horizontalBleed(bleed)
            .clickable(role = Role.Button, onClickLabel = toggleLabel) {
                if (expanded) tokenVisible = false
                expanded = !expanded
            }
            .padding(horizontal = bleed),
        horizontalArrangement = Arrangement.spacedBy(MaaDesignTokens.Spacing.xs),
        verticalAlignment = Alignment.CenterVertically,
    ) {
        UpdateRowLabel(stringResource(R.string.settings_update_github_token))
        Spacer(Modifier.weight(1f))
        if (!expanded) {
            Text(
                text = stringResource(
                    if (update.githubToken.isEmpty()) R.string.settings_update_github_token_unset
                    else R.string.settings_update_github_token_saved,
                ),
                style = MaterialTheme.typography.bodySmall,
                color = MaterialTheme.colorScheme.onSurfaceVariant,
            )
        }
        Icon(
            imageVector = if (expanded) MaaIcons.ChevronUp else MaaIcons.ChevronDown,
            contentDescription = toggleLabel,
            tint = MaterialTheme.colorScheme.onSurfaceVariant,
            modifier = Modifier.size(MaaDesignTokens.IconSize.md),
        )
    }
    AnimatedVisibility(
        visible = expanded,
        enter = expandVertically(expandFrom = Alignment.Top) + fadeIn(),
        exit = shrinkVertically(shrinkTowards = Alignment.Top) + fadeOut(),
    ) {
        Column(
            modifier = Modifier.fillMaxWidth(),
            verticalArrangement = Arrangement.spacedBy(MaaDesignTokens.Spacing.xs),
        ) {
            ITextFieldWithFocus(
                value = update.githubToken,
                onValueChange = { onSettingsIntent(SettingsIntent.SetGithubToken(it)) },
                onFocusLost = {},
                enabled = settingsEnabled,
                placeholder = stringResource(R.string.settings_update_github_token_placeholder),
                keyboardOptions = KeyboardOptions(keyboardType = KeyboardType.Password),
                visualTransformation = if (tokenVisible) VisualTransformation.None else PasswordVisualTransformation(),
                trailingIcon = {
                    Row {
                        if (update.githubToken.isNotEmpty()) {
                            IconButton(
                                enabled = settingsEnabled,
                                onClick = { onSettingsIntent(SettingsIntent.SetGithubToken("")) },
                            ) {
                                Icon(
                                    imageVector = Icons.Outlined.Close,
                                    contentDescription = stringResource(R.string.settings_update_github_token_clear),
                                )
                            }
                        }
                        IconButton(onClick = { tokenVisible = !tokenVisible }) {
                            Icon(
                                imageVector = if (tokenVisible) Icons.Outlined.VisibilityOff else Icons.Outlined.Visibility,
                                contentDescription = stringResource(
                                    if (tokenVisible) R.string.settings_update_github_token_hide
                                    else R.string.settings_update_github_token_show,
                                ),
                            )
                        }
                    }
                },
            )
            Text(
                text = stringResource(R.string.settings_update_github_token_desc),
                style = MaterialTheme.typography.bodySmall,
                color = MaterialTheme.colorScheme.onSurfaceVariant,
            )
            Text(
                text = stringResource(R.string.settings_update_github_token_create),
                style = MaterialTheme.typography.bodySmall,
                color = MaterialTheme.colorScheme.primary,
                modifier = Modifier
                    .clip(RoundedCornerShape(MaaTheme.style.radii.button))
                    .clickable(role = Role.Button) {
                        val intent = Intent(Intent.ACTION_VIEW, GITHUB_PAT_CREATE_URL.toUri())
                            .addFlags(Intent.FLAG_ACTIVITY_NEW_TASK)
                        runCatching { context.startActivity(intent) }
                            .onFailure { Timber.w(it, "No activity handles the GitHub token link") }
                    },
            )
        }
    }
}

/** CDK 校验结果一行；没填或刚改过时不占位 */
@Composable
private fun CdkStatusLine(status: CdkStatus) {
    val palette = MaaTheme.palette
    val result = when (status) {
        CdkStatus.None -> return
        CdkStatus.Checking -> null
        is CdkStatus.Done -> status.result
    }
    val (text, color) = when (result) {
        null -> stringResource(R.string.settings_update_cdk_checking) to MaterialTheme.colorScheme.onSurfaceVariant

        CdkVerification.Unverified ->
            stringResource(R.string.settings_update_cdk_unverified) to MaterialTheme.colorScheme.onSurfaceVariant

        is CdkVerification.Rejected -> result.reason.message.asString() to MaterialTheme.colorScheme.error

        is CdkVerification.Valid -> when (val days = cdkDaysLeft(result.expiresAtSec, System.currentTimeMillis())) {
            null -> stringResource(R.string.settings_update_cdk_valid_no_expiry) to palette.success.content
            0 -> UpdateCheckFailure.CDK_EXPIRED.message.asString() to MaterialTheme.colorScheme.error
            else -> pluralStringResource(R.plurals.settings_update_cdk_days_left, days, days) to
                if (days <= CDK_EXPIRY_WARNING_DAYS) palette.warning.content else palette.success.content
        }
    }
    Text(text = text, style = MaterialTheme.typography.bodySmall, color = color)
}

@Composable
private fun DownloadProgressRow(
    update: UpdatePanelState,
    onSettingsIntent: (SettingsIntent) -> Unit,
) {
    Row(
        modifier = Modifier.fillMaxWidth(),
        verticalAlignment = Alignment.CenterVertically,
        horizontalArrangement = Arrangement.spacedBy(MaaDesignTokens.Spacing.sm),
    ) {
        if (update.totalBytes > 0) {
            LinearProgressIndicator(
                progress = { update.downloadedBytes.toFloat() / update.totalBytes },
                modifier = Modifier.weight(1f),
            )
            Text(
                text = "${update.downloadedBytes.coerceAtLeast(0L) * 100 / update.totalBytes}%",
                style = MaterialTheme.typography.bodySmall,
                color = MaterialTheme.colorScheme.onSurfaceVariant,
            )
        } else {
            // 总长未知：不确定进度条，没有可算的百分比
            LinearProgressIndicator(modifier = Modifier.weight(1f))
        }
        if (update.bytesPerSecond >= 0) {
            Text(
                text = formatSpeed(update.bytesPerSecond),
                style = MaterialTheme.typography.bodySmall,
                color = MaterialTheme.colorScheme.onSurfaceVariant,
            )
        }
        IconButton(
            onClick = { onSettingsIntent(SettingsIntent.CancelDownload) },
            modifier = Modifier.size(MaaDesignTokens.IconContainer.sm),
        ) {
            Icon(
                imageVector = Icons.Outlined.Close,
                contentDescription = stringResource(R.string.settings_update_cancel_download),
                modifier = Modifier.size(MaaDesignTokens.IconSize.sm),
            )
        }
    }
}

@Composable
private fun UpdateStatus(update: UpdatePanelState) {
    // 检查结果不在这里出：新版本与失败走弹窗，已是最新走 Toast（SettingsEffect.ShowMessage）
    update.errorMessage?.let {
        Text(
            text = it.asString(),
            style = MaterialTheme.typography.bodySmall,
            color = MaterialTheme.colorScheme.error,
        )
    }
}
