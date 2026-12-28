package com.aliothmoon.maafw.ui.settings

import androidx.compose.animation.AnimatedVisibility
import androidx.compose.foundation.layout.Arrangement
import androidx.compose.foundation.layout.Column
import androidx.compose.foundation.layout.ColumnScope
import androidx.compose.foundation.layout.Row
import androidx.compose.foundation.layout.fillMaxWidth
import androidx.compose.foundation.layout.heightIn
import androidx.compose.foundation.layout.padding
import androidx.compose.material.icons.Icons
import androidx.compose.material.icons.outlined.Tune
import androidx.compose.material3.MaterialTheme
import androidx.compose.material3.Text
import androidx.compose.runtime.Composable
import androidx.compose.runtime.LaunchedEffect
import androidx.compose.runtime.getValue
import androidx.compose.runtime.key
import androidx.compose.runtime.mutableStateOf
import androidx.compose.runtime.saveable.rememberSaveable
import androidx.compose.runtime.setValue
import androidx.compose.ui.Alignment
import androidx.compose.ui.Modifier
import androidx.compose.ui.graphics.vector.ImageVector
import androidx.compose.ui.res.stringResource
import androidx.compose.ui.semantics.Role
import androidx.compose.ui.semantics.role
import androidx.compose.ui.semantics.semantics
import androidx.compose.ui.unit.dp
import com.aliothmoon.maafw.R
import com.aliothmoon.maafw.domain.OptionEditorState
import com.aliothmoon.maafw.domain.OptionKind
import com.aliothmoon.maafw.domain.OptionValue
import com.aliothmoon.maafw.session.SessionIntent
import com.aliothmoon.maafw.session.SessionUiState
import com.aliothmoon.maafw.settings.SettingsIntent
import com.aliothmoon.maafw.settings.SettingsUiState
import com.aliothmoon.maafw.settings.search.SettingAnchors
import com.aliothmoon.maafw.settings.search.SettingsSections
import com.aliothmoon.maafw.theme.MaaDesignTokens
import com.aliothmoon.maafw.theme.MaaIcons
import com.aliothmoon.maafw.ui.components.CardCollapse
import com.aliothmoon.maafw.ui.components.CardExpand
import com.aliothmoon.maafw.ui.components.LocalCardRowBleed
import com.aliothmoon.maafw.ui.components.MaaDescriptionPanel
import com.aliothmoon.maafw.ui.components.MaaExpandChevron
import com.aliothmoon.maafw.ui.components.MaaExpandableSettingRow
import com.aliothmoon.maafw.ui.components.MaaMarkdown
import com.aliothmoon.maafw.ui.components.MaaPiIcon
import com.aliothmoon.maafw.ui.components.MaaSettingsSection
import com.aliothmoon.maafw.ui.components.cardRowClickable
import com.aliothmoon.maafw.ui.options.OptionEditorList
import com.aliothmoon.maafw.ui.settings.search.SettingSearchTarget
import com.aliothmoon.maafw.ui.settings.search.anchorRevealToken
import com.aliothmoon.maafw.ui.settings.search.sectionPrefixRevealToken
import com.aliothmoon.maafw.ui.settings.search.sectionRevealToken

/**
 * 任务设置分组卡（默认展开，始终渲染）：
 * - 未分进 PI `setting[]` 的全局选项（如 `Game_ClientServer`、`Global_FootprintsUnifiedPolicy`）
 *   拆成各自独立的一级可折叠抽屉行，不再包在多余的「通用」子区下；
 * - 若项目定义了显式 `setting[]` 分区，以及资源/控制器选项，照常保留渲染；
 * - 末尾直接承接「单轮超时后自动停止」与「单任务失败后继续队列」。
 */
@Composable
internal fun TaskSettingsGroup(
    state: SessionUiState,
    settingsState: SettingsUiState,
    onIntent: (SessionIntent) -> Unit,
    onSettingsIntent: (SettingsIntent) -> Unit,
) {
    val revealToken = sectionRevealToken(SettingsSections.DURATION)
        ?: sectionRevealToken(SettingsSections.PI_GLOBAL)
        ?: sectionPrefixRevealToken(SettingsSections.PI_PREFIX)
    MaaSettingsSection(
        title = stringResource(R.string.settings_group_task),
        info = stringResource(R.string.settings_group_task_desc),
        revealToken = revealToken,
        dividerInset = 0.dp,
        initialExpanded = true,
    ) {
        TaskSettingCards(state, onIntent)
        ResourceOptionCard(state, onIntent)
        ControllerOptionCard(state, onIntent)
        RunDurationRow(
            state = settingsState,
            onSettingsIntent = onSettingsIntent,
            activeConfigLimitMinutes = state.activeConfiguration?.runDurationLimitMinutes,
            running = state.configurationLocked,
        )
        QueueResilienceRow(settingsState, onSettingsIntent)
        StartupRecoverySection(settingsState, onSettingsIntent)
    }
}

/**
 * PI `setting[]` 分区与顶层全局选项：
 * - 显式声明的 `setting[]` 分区保留子区折叠；
 * - 未归属任何分区的 `globalOptions` 直接平铺为独立的一级可折叠 [MaaExpandableSettingRow] 抽屉。
 */
@Composable
private fun TaskSettingCards(state: SessionUiState, onIntent: (SessionIntent) -> Unit) {
    val onSetOption: (String, OptionValue) -> Unit = { name, value ->
        onIntent(SessionIntent.SetGlobalOption(name, value))
    }
    state.settingSections.forEach { section ->
        // 分区会随 PI 更新增减、重排；按名字 key 住，折叠态才跟着分区走而不是跟着位置走
        key(section.name) {
            TaskSettingSubSection(
                title = section.label,
                icon = section.icon,
                revealToken = sectionRevealToken(SettingsSections.projectSection(section.name)),
            ) {
                section.description?.let {
                    MaaDescriptionPanel {
                        MaaMarkdown(text = it, color = MaterialTheme.colorScheme.onSecondaryContainer)
                    }
                }
                OptionEditorList(
                    options = section.options,
                    locked = state.configurationLocked,
                    onSetOption = onSetOption,
                    // 同一个选项可以进好几个分区，锚点按分区分开，免得几处同时滚动、闪烁
                    searchAnchor = { SettingAnchors.projectOption(SettingsSections.projectSection(section.name), it.name) },
                )
            }
        }
    }
    val grouped = state.settingSections.flatMapTo(mutableSetOf()) { section -> section.options.map { it.name } }
    val ungrouped = state.globalOptions.filterNot { it.name in grouped }
    ungrouped.forEach {
        key(it.name) {
            val anchor = SettingAnchors.projectOption(SettingsSections.PI_GLOBAL, it.name)
            GlobalOptionDrawerRow(
                option = it,
                anchor = anchor,
                locked = state.configurationLocked,
                onSetOption = onSetOption,
            )
        }
    }
}

@Composable
private fun GlobalOptionDrawerRow(
    option: OptionEditorState,
    anchor: String,
    locked: Boolean,
    onSetOption: (String, OptionValue) -> Unit,
) {
    var expanded by rememberSaveable(option.name) { mutableStateOf(false) }
    val anchorReveal = anchorRevealToken(anchor)
    LaunchedEffect(anchorReveal) {
        if (anchorReveal != null) expanded = true
    }

    SettingSearchTarget(anchor) {
        MaaExpandableSettingRow(
            title = option.label.ifBlank { option.name },
            expanded = expanded,
            onExpandedChange = { expanded = it },
            icon = globalOptionLeadingIcon(option.name),
            value = summarizeGlobalOptionValue(option),
            footerInset = false,
        ) {
            OptionEditorList(
                options = listOf(option),
                locked = locked,
                onSetOption = onSetOption,
            )
        }
    }
}

private fun globalOptionLeadingIcon(optionName: String): ImageVector = when (optionName) {
    "Game_ClientServer" -> MaaIcons.Language
    else -> Icons.Outlined.Tune
}

/** 提取行尾紧凑摘要：剥离括号附注并限长，避免挤压窄屏下的左侧标题。 */
private fun summarizeGlobalOptionValue(option: OptionEditorState): String? {
    val raw = when (option.kind) {
        OptionKind.Select, OptionKind.Switch -> option.activeCases.firstOrNull()?.label
        OptionKind.Checkbox -> option.activeCases
            .take(2)
            .joinToString(" / ") { stripParentheticalHint(it.label) }
            .takeIf(String::isNotBlank)
        OptionKind.Input -> option.inputs
            .firstOrNull { !it.password && it.value.isNotBlank() }
            ?.value
    } ?: return null
    val compact = stripParentheticalHint(raw)
    return if (compact.length > 14) "${compact.take(13)}..." else compact
}

private fun stripParentheticalHint(label: String): String {
    val cutIndex = listOf(label.indexOf('('), label.indexOf('\uFF08'))
        .filter { it > 0 }
        .minOrNull()
    return (if (cutIndex != null) label.substring(0, cutIndex) else label).trim()
}

/**
 * 落在设置页而不是首页资源选择：`resource.option` 对所有运行配置生效，只随当前资源换一份
 *
 * 名取「资源设置」：和「任务设置」内其余子区并列，值按 resource name 分桶
 */
@Composable
private fun ResourceOptionCard(state: SessionUiState, onIntent: (SessionIntent) -> Unit) {
    if (state.resourceOptions.isEmpty()) return
    val resourceName = state.environment?.resource?.name ?: return
    TaskSettingSubSection(
        title = stringResource(R.string.settings_section_resource_option),
        revealToken = sectionRevealToken(SettingsSections.PI_RESOURCE),
    ) {
        OptionEditorList(
            options = state.resourceOptions,
            locked = state.configurationLocked,
            searchAnchor = { SettingAnchors.projectOption(SettingsSections.PI_RESOURCE, it.name) },
            onSetOption = { name, value ->
                onIntent(SessionIntent.SetResourceOption(resourceName, name, value))
            },
        )
    }
}

/** 同 [ResourceOptionCard]：`controller.option` 对所有运行配置生效，值按 controller name 分桶 */
@Composable
private fun ControllerOptionCard(state: SessionUiState, onIntent: (SessionIntent) -> Unit) {
    if (state.controllerOptions.isEmpty()) return
    val controllerName = state.environment?.controller?.name ?: return
    TaskSettingSubSection(
        title = stringResource(R.string.settings_section_controller_option),
        revealToken = sectionRevealToken(SettingsSections.PI_CONTROLLER),
    ) {
        OptionEditorList(
            options = state.controllerOptions,
            locked = state.configurationLocked,
            searchAnchor = { SettingAnchors.projectOption(SettingsSections.PI_CONTROLLER, it.name) },
            onSetOption = { name, value ->
                onIntent(SessionIntent.SetControllerOption(controllerName, name, value))
            },
        )
    }
}

/**
 * 任务设置卡内的可折叠子分区：56dp 标准行高，默认收起（分区一多整页全是选项，不看 PI 的 default_expand）
 */
@Composable
private fun TaskSettingSubSection(
    title: String,
    icon: String? = null,
    revealToken: Any? = null,
    content: @Composable ColumnScope.() -> Unit,
) {
    var expanded by rememberSaveable { mutableStateOf(false) }
    if (revealToken != null) {
        LaunchedEffect(revealToken) { expanded = true }
    }
    Column(modifier = Modifier.fillMaxWidth()) {
        Row(
            modifier = Modifier
                .fillMaxWidth()
                .cardRowClickable(LocalCardRowBleed.current) { expanded = !expanded }
                .semantics { role = Role.Button }
                .heightIn(min = MaaDesignTokens.RowHeight.setting)
                .padding(vertical = MaaDesignTokens.Spacing.sm),
            verticalAlignment = Alignment.CenterVertically,
            horizontalArrangement = Arrangement.spacedBy(MaaDesignTokens.Spacing.sm),
        ) {
            icon?.let { MaaPiIcon(it, MaaDesignTokens.IconSize.md, null) }
            Text(
                text = title,
                style = MaterialTheme.typography.bodyLarge,
                color = MaterialTheme.colorScheme.onSurface,
                modifier = Modifier.weight(1f),
            )
            MaaExpandChevron(expanded)
        }
        AnimatedVisibility(visible = expanded, enter = CardExpand, exit = CardCollapse) {
            Column(
                modifier = Modifier
                    .fillMaxWidth()
                    .padding(bottom = MaaDesignTokens.Spacing.md),
                verticalArrangement = Arrangement.spacedBy(MaaDesignTokens.Spacing.sm),
                content = content,
            )
        }
    }
}
