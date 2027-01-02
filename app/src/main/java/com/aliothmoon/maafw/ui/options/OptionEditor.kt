package com.aliothmoon.maafw.ui.options

import androidx.compose.foundation.clickable
import androidx.compose.foundation.layout.Arrangement
import androidx.compose.foundation.layout.Column
import androidx.compose.foundation.layout.ExperimentalLayoutApi
import androidx.compose.foundation.layout.FlowRow
import androidx.compose.foundation.layout.Row
import androidx.compose.foundation.layout.fillMaxWidth
import androidx.compose.foundation.layout.padding
import androidx.compose.foundation.layout.size
import androidx.compose.foundation.shape.RoundedCornerShape
import androidx.compose.foundation.text.KeyboardOptions
import androidx.compose.material3.AlertDialog
import androidx.compose.material3.Icon
import androidx.compose.material3.IconButton
import androidx.compose.material3.MaterialTheme
import androidx.compose.material3.OutlinedTextField
import androidx.compose.material3.Surface
import androidx.compose.material3.Text
import androidx.compose.material3.TextButton
import androidx.compose.runtime.Composable
import androidx.compose.runtime.getValue
import androidx.compose.runtime.mutableStateOf
import androidx.compose.runtime.remember
import androidx.compose.runtime.setValue
import androidx.compose.ui.Alignment
import androidx.compose.ui.Modifier
import androidx.compose.ui.res.stringResource
import androidx.compose.ui.unit.Dp
import com.aliothmoon.maafw.R
import com.aliothmoon.maafw.customseq.CUSTOM_SEQ_STEPS_OPTION
import com.aliothmoon.maafw.domain.OptionCaseState
import com.aliothmoon.maafw.domain.OptionEditorState
import com.aliothmoon.maafw.domain.OptionKind
import com.aliothmoon.maafw.domain.OptionValue
import com.aliothmoon.maafw.domain.standardSwitchCases
import com.aliothmoon.maafw.domain.validateInputCandidate
import com.aliothmoon.maafw.i18n.asString
import com.aliothmoon.maafw.theme.MaaDesignTokens
import com.aliothmoon.maafw.theme.MaaIcons
import com.aliothmoon.maafw.theme.MaaTheme
import com.aliothmoon.maafw.ui.components.MaaCard
import com.aliothmoon.maafw.ui.components.MaaChoiceChip
import com.aliothmoon.maafw.ui.components.MaaDescriptionPanel
import com.aliothmoon.maafw.ui.components.MaaFieldLabel
import com.aliothmoon.maafw.ui.components.MaaLabeledControlRow
import com.aliothmoon.maafw.ui.components.MaaMarkdown
import com.aliothmoon.maafw.ui.components.MaaPiIcon
import com.aliothmoon.maafw.ui.components.MaaSwitch
import com.aliothmoon.maafw.ui.customseq.CustomSequenceOptionEditor
import com.aliothmoon.maafw.ui.customseq.RecoveryMovementStepsEditor
import com.aliothmoon.maafw.ui.customseq.isRecoveryMovementStepsOption
import com.aliothmoon.maafw.ui.settings.search.SettingSearchTarget

/** 超过该字符数的长选项说明默认收起为首句摘要，点击「展开详情」查看全文。 */
internal const val OPTION_DESC_COLLAPSE_THRESHOLD = 100

internal fun shouldCollapseOptionDescription(description: String): Boolean =
    description.trim().length > OPTION_DESC_COLLAPSE_THRESHOLD

/**
 * 提取长选项描述的首句摘要：优先在首个自然句末标点或段尾截断，
 * 避免切断小数（如 `0.85`）与版本号（如 `v0.4.0`）；超长单句平滑截断并附省略号。
 */
internal fun extractOptionDescriptionSummary(
    description: String,
    maxLength: Int = OPTION_DESC_COLLAPSE_THRESHOLD,
): String {
    val trimmed = description.trim()
    if (trimmed.length <= maxLength) return trimmed

    val firstParagraph = trimmed.lineSequence().firstOrNull { it.isNotBlank() }?.trim().orEmpty()
    val candidate = firstParagraph.ifEmpty { trimmed }
    val sentenceEnd = findFirstSentenceEnd(candidate)
    if (sentenceEnd in 1..maxLength) {
        return candidate.substring(0, sentenceEnd).trimEnd()
    }

    val hardCut = candidate.substring(0, maxLength).trimEnd()
    val lastSpace = hardCut.lastIndexOf(' ')
    val cleanCut = if (lastSpace > maxLength * 2 / 3) hardCut.substring(0, lastSpace).trimEnd() else hardCut
    return "$cleanCut…"
}

private fun findFirstSentenceEnd(text: String): Int {
    for (i in text.indices) {
        val ch = text[i]
        if (ch == '。' || ch == '！' || ch == '？' || ch == '；') {
            return i + 1
        }
        if (ch == '!' || ch == '?') {
            return i + 1
        }
        if (ch == '.') {
            val prevIsDigit = i > 0 && text[i - 1].isDigit()
            val nextIsWhitespaceOrEnd = i == text.lastIndex || text[i + 1].isWhitespace()
            if (!prevIsDigit && nextIsWhitespaceOrEnd) {
                return i + 1
            }
        }
    }
    return -1
}

/**
 * 按 OptionEditorState 树渲染；子 option 与父共用 task 级 value map
 * carded：顶层各包白卡；缩进/字号见 docs/design-system.md §5.1
 */
@Composable
fun OptionEditorList(
    options: List<OptionEditorState>,
    locked: Boolean,
    onSetOption: (String, OptionValue) -> Unit,
    modifier: Modifier = Modifier,
    carded: Boolean = false,
    /** 设置搜索的锚点；只给顶层选项，子选项要父选项选到某支才出现，定位不到 */
    searchAnchor: ((OptionEditorState) -> String)? = null,
) {
    Column(
        modifier = modifier.fillMaxWidth(),
        verticalArrangement = Arrangement.spacedBy(
            if (carded) MaaDesignTokens.Spacing.sm else MaaDesignTokens.Spacing.md,
        ),
    ) {
        options.forEach { option ->
            val item: @Composable () -> Unit = {
                if (carded) {
                    CardedOptionItem(option, locked, onSetOption)
                } else {
                    OptionEditorItem(option, locked, onSetOption)
                }
            }
            if (searchAnchor != null && option.depth == 0) {
                SettingSearchTarget(searchAnchor(option)) { item() }
            } else {
                item()
            }
        }
    }
}

@Composable
private fun CardedOptionItem(
    option: OptionEditorState,
    locked: Boolean,
    onSetOption: (String, OptionValue) -> Unit,
) {
    val switchCases = option.standardSwitchCases()
    val helpSpec = optionHelpDialogSpec(option.name)
    val useHeaderHelpSwitch = helpSpec != null && switchCases != null && !option.description.isNullOrBlank()
    val useHeaderHelpGeneric = helpSpec != null && switchCases == null && !option.description.isNullOrBlank()
    val customHeader = useHeaderHelpSwitch || useHeaderHelpGeneric
    MaaCard(
        title = if (customHeader) null else option.label,
        leading = if (customHeader) null else option.icon?.let { { MaaPiIcon(it, optionIconSize(option.depth), null) } },
        trailing = if (!customHeader && switchCases != null) {
            { OptionSwitch(option, switchCases, locked, onSetOption) }
        } else {
            null
        },
    ) {
        if (useHeaderHelpSwitch) {
            HelpSwitchRow(
                option = option,
                cases = switchCases,
                helpSpec = helpSpec,
                labelStyle = MaterialTheme.typography.titleMedium,
                locked = locked,
                onSetOption = onSetOption,
            )
        } else {
            if (useHeaderHelpGeneric) {
                HelpTitleRow(
                    option = option,
                    helpSpec = helpSpec,
                    labelStyle = MaterialTheme.typography.titleMedium,
                )
            }
            when (option.kind) {
                OptionKind.Select, OptionKind.Switch ->
                    if (switchCases == null) ChoiceChipFlow(option, locked, onSetOption)

                OptionKind.Checkbox -> CheckboxCases(option, locked, onSetOption)
                OptionKind.Input -> InputFields(option, locked, onSetOption)
            }
        }
        OptionDescriptionAndChildren(option, locked, onSetOption)
    }
}

@Composable
private fun OptionEditorItem(
    option: OptionEditorState,
    locked: Boolean,
    onSetOption: (String, OptionValue) -> Unit,
) {
    Column(
        modifier = Modifier.fillMaxWidth(),
        verticalArrangement = Arrangement.spacedBy(MaaDesignTokens.Spacing.xs),
    ) {
        when (option.kind) {
            OptionKind.Select -> SelectEditor(option, locked, onSetOption)
            OptionKind.Switch -> SwitchEditor(option, locked, onSetOption)
            OptionKind.Checkbox -> CheckboxEditor(option, locked, onSetOption)
            OptionKind.Input -> InputEditor(option, locked, onSetOption)
        }
        OptionDescriptionAndChildren(option, locked, onSetOption)
    }
}

@Composable
private fun OptionDescriptionAndChildren(
    option: OptionEditorState,
    locked: Boolean,
    onSetOption: (String, OptionValue) -> Unit,
) {
    // 标准两态 Switch 不经过 ChoiceChipFlow / CheckboxCases；若当前选中分支带有说明，在此补齐轻量提示条
    if (option.standardSwitchCases() != null) {
        ActiveCaseDescriptionHint(activeCases = option.activeCases, showCaseLabel = false)
    }
    if (!hasOptionHelpDialog(option.name)) {
        option.description?.takeIf(String::isNotBlank)?.let { desc ->
            CollapsibleOptionDescription(optionName = option.name, description = desc)
        }
    }
    val children = option.activeCases.flatMap { it.children }
    if (children.isNotEmpty()) {
        OptionEditorList(
            options = children,
            locked = locked,
            onSetOption = onSetOption,
            modifier = Modifier.padding(start = MaaDesignTokens.Spacing.sm),
        )
    }
}

/**
 * 选项说明面板：<= 100 字符直出全文；超过 100 字符默认收起为首句摘要，
 * 附带 `MaaIcons.Help` 问号图标与「展开详情 / 收起详情」轻量切换。
 */
@Composable
private fun CollapsibleOptionDescription(
    optionName: String,
    description: String,
) {
    val collapsible = remember(description) { shouldCollapseOptionDescription(description) }
    if (!collapsible) {
        MaaDescriptionPanel {
            MaaMarkdown(
                text = description,
                color = MaterialTheme.colorScheme.onSecondaryContainer,
            )
        }
        return
    }

    var expanded by remember(optionName) { mutableStateOf(false) }
    val summary = remember(description) { extractOptionDescriptionSummary(description) }
    MaaDescriptionPanel {
        Column(verticalArrangement = Arrangement.spacedBy(MaaDesignTokens.Spacing.xs)) {
            MaaMarkdown(
                text = if (expanded) description else summary,
                color = MaterialTheme.colorScheme.onSecondaryContainer,
            )
            Row(
                modifier = Modifier
                    .clickable { expanded = !expanded }
                    .padding(vertical = MaaDesignTokens.Spacing.xxs),
                verticalAlignment = Alignment.CenterVertically,
                horizontalArrangement = Arrangement.spacedBy(MaaDesignTokens.Spacing.xxs),
            ) {
                Icon(
                    imageVector = MaaIcons.Help,
                    contentDescription = null,
                    tint = MaterialTheme.colorScheme.primary,
                    modifier = Modifier.size(MaaDesignTokens.IconSize.xs),
                )
                Text(
                    text = stringResource(
                        if (expanded) R.string.option_desc_collapse_detail
                        else R.string.option_desc_expand_detail,
                    ),
                    style = MaterialTheme.typography.labelMedium,
                    color = MaterialTheme.colorScheme.primary,
                )
            }
        }
    }
}

/**
 * 在 ChoiceChipFlow / CheckboxCases 下方展示当前选中 `OptionCaseState.description`：
 * 仅在非空时渲染轻量提示条，未配置分支说明时零占位、零视觉噪音。
 */
@Composable
private fun ActiveCaseDescriptionHint(
    activeCases: List<OptionCaseState>,
    showCaseLabel: Boolean,
) {
    val described = remember(activeCases) {
        activeCases.filter { !it.description.isNullOrBlank() }
    }
    if (described.isEmpty()) return

    Surface(
        color = MaterialTheme.colorScheme.surfaceContainerLow,
        shape = RoundedCornerShape(MaaTheme.style.radii.inner),
        modifier = Modifier.fillMaxWidth(),
    ) {
        Column(
            modifier = Modifier.padding(
                horizontal = MaaDesignTokens.Spacing.sm,
                vertical = MaaDesignTokens.Spacing.xs,
            ),
            verticalArrangement = Arrangement.spacedBy(MaaDesignTokens.Spacing.xxs),
        ) {
            described.forEach { case ->
                val text = if (showCaseLabel && case.label.isNotBlank()) {
                    "${case.label}: ${case.description.orEmpty()}"
                } else {
                    case.description.orEmpty()
                }
                Text(
                    text = text,
                    style = MaterialTheme.typography.bodySmall,
                    color = MaterialTheme.colorScheme.onSurfaceVariant,
                )
            }
        }
    }
}

@Composable
private fun optionLabelStyle(depth: Int) = when {
    depth <= 1 -> MaterialTheme.typography.bodyLarge
    depth == 2 -> MaterialTheme.typography.bodyMedium
    else -> MaterialTheme.typography.bodySmall
}

private fun optionIconSize(depth: Int): Dp =
    if (depth <= 2) MaaDesignTokens.IconSize.sm else MaaDesignTokens.IconSize.xs

/**
 * 选项树靠缩进对齐，无图标就不占位——补空槽反而让同层的行左缘错开
 *
 * 这是「标签在上、选择在下」的那种：首层跟 [MaaFieldLabel] 同款（设置页「主题」那样），
 * 按 bodyLarge 排会比同页的字段标签大一号；开关行不走这里，它和设置页的开关行同款
 */
@Composable
private fun OptionLabelRow(option: OptionEditorState) {
    Row(
        verticalAlignment = Alignment.CenterVertically,
        horizontalArrangement = Arrangement.spacedBy(MaaDesignTokens.Spacing.xs),
    ) {
        MaaPiIcon(option.icon, optionIconSize(option.depth), null)
        if (option.depth <= 1) {
            MaaFieldLabel(option.label)
        } else {
            Text(text = option.label, style = optionLabelStyle(option.depth))
        }
    }
}

@Composable
private fun SelectEditor(
    option: OptionEditorState,
    locked: Boolean,
    onSetOption: (String, OptionValue) -> Unit,
) {
    Column(verticalArrangement = Arrangement.spacedBy(MaaDesignTokens.Spacing.xs)) {
        OptionLabelRow(option)
        ChoiceChipFlow(option, locked, onSetOption)
    }
}

@OptIn(ExperimentalLayoutApi::class)
@Composable
private fun ChoiceChipFlow(
    option: OptionEditorState,
    locked: Boolean,
    onSetOption: (String, OptionValue) -> Unit,
) {
    Column(
        modifier = Modifier.fillMaxWidth(),
        verticalArrangement = Arrangement.spacedBy(MaaDesignTokens.Spacing.xs),
    ) {
        FlowRow(
            modifier = Modifier.fillMaxWidth(),
            horizontalArrangement = Arrangement.spacedBy(MaaDesignTokens.Spacing.xs),
            verticalArrangement = Arrangement.spacedBy(MaaDesignTokens.Spacing.xs),
        ) {
            option.cases.forEach { case ->
                MaaChoiceChip(
                    label = case.label,
                    selected = case.active,
                    enabled = !locked,
                    leading = case.icon?.let { { MaaPiIcon(it, MaaDesignTokens.IconSize.xs, null) } },
                    onClick = { onSetOption(option.name, OptionValue.SingleCase(case.name)) },
                )
            }
        }
        ActiveCaseDescriptionHint(activeCases = option.activeCases, showCaseLabel = false)
    }
}

@Composable
private fun OptionSwitch(
    option: OptionEditorState,
    cases: Pair<OptionCaseState, OptionCaseState>,
    locked: Boolean,
    onSetOption: (String, OptionValue) -> Unit,
) {
    val (onCase, offCase) = cases
    MaaSwitch(
        checked = option.activeCases.firstOrNull()?.name == onCase.name,
        onCheckedChange = { checked ->
            onSetOption(
                option.name,
                OptionValue.SingleCase(if (checked) onCase.name else offCase.name),
            )
        },
        enabled = !locked,
    )
}

internal data class OptionHelpDialogSpec(
    val titleRes: Int,
    val contentDescriptionRes: Int,
)

internal fun isInitStartPointOption(optionName: String): Boolean =
    optionName.endsWith("_InitStartPoint")

internal fun optionHelpDialogSpec(optionName: String): OptionHelpDialogSpec? = when {
    isInitStartPointOption(optionName) -> OptionHelpDialogSpec(
        titleRes = R.string.option_init_start_point_help_title,
        contentDescriptionRes = R.string.option_init_start_point_help_cd,
    )
    optionName == "FriendChat_FilterEnabled" -> OptionHelpDialogSpec(
        titleRes = R.string.option_friend_chat_filter_help_title,
        contentDescriptionRes = R.string.option_friend_chat_filter_help_cd,
    )
    optionName == DAILY_NEIGHBOR_PLAN_OPTION -> OptionHelpDialogSpec(
        titleRes = R.string.option_daily_neighbor_plan_help_title,
        contentDescriptionRes = R.string.option_daily_neighbor_plan_help_cd,
    )
    else -> null
}

internal fun hasOptionHelpDialog(optionName: String): Boolean =
    optionHelpDialogSpec(optionName) != null

@Composable
private fun HelpSwitchRow(
    option: OptionEditorState,
    cases: Pair<OptionCaseState, OptionCaseState>,
    helpSpec: OptionHelpDialogSpec,
    labelStyle: androidx.compose.ui.text.TextStyle,
    locked: Boolean,
    onSetOption: (String, OptionValue) -> Unit,
) {
    var showHelpDialog by remember(option.name) { mutableStateOf(false) }
    Row(
        modifier = Modifier.fillMaxWidth(),
        verticalAlignment = Alignment.CenterVertically,
        horizontalArrangement = Arrangement.spacedBy(MaaDesignTokens.Spacing.xs),
    ) {
        option.icon?.let { MaaPiIcon(it, optionIconSize(option.depth), null) }
        Row(
            modifier = Modifier.weight(1f),
            verticalAlignment = Alignment.CenterVertically,
            horizontalArrangement = Arrangement.spacedBy(MaaDesignTokens.Spacing.xxs),
        ) {
            Text(
                text = option.label,
                style = labelStyle,
            )
            IconButton(
                onClick = { showHelpDialog = true },
                modifier = Modifier.size(MaaDesignTokens.IconSize.md),
            ) {
                Icon(
                    imageVector = MaaIcons.Help,
                    contentDescription = stringResource(helpSpec.contentDescriptionRes),
                    tint = MaterialTheme.colorScheme.primary,
                    modifier = Modifier.size(MaaDesignTokens.IconSize.sm),
                )
            }
        }
        OptionSwitch(option, cases, locked, onSetOption)
    }
    if (showHelpDialog) {
        AlertDialog(
            onDismissRequest = { showHelpDialog = false },
            icon = {
                Icon(
                    imageVector = MaaIcons.Help,
                    contentDescription = null,
                    tint = MaterialTheme.colorScheme.primary,
                )
            },
            title = { Text(stringResource(helpSpec.titleRes)) },
            text = {
                MaaMarkdown(
                    text = option.description.orEmpty(),
                    color = MaterialTheme.colorScheme.onSurfaceVariant,
                )
            },
            confirmButton = {
                TextButton(onClick = { showHelpDialog = false }) {
                    Text(stringResource(R.string.option_init_start_point_help_confirm))
                }
            },
        )
    }
}

@Composable
private fun HelpTitleRow(
    option: OptionEditorState,
    helpSpec: OptionHelpDialogSpec,
    labelStyle: androidx.compose.ui.text.TextStyle,
) {
    var showHelpDialog by remember(option.name) { mutableStateOf(false) }
    Row(
        modifier = Modifier.fillMaxWidth(),
        verticalAlignment = Alignment.CenterVertically,
        horizontalArrangement = Arrangement.spacedBy(MaaDesignTokens.Spacing.xs),
    ) {
        option.icon?.let { MaaPiIcon(it, optionIconSize(option.depth), null) }
        Row(
            modifier = Modifier.weight(1f),
            verticalAlignment = Alignment.CenterVertically,
            horizontalArrangement = Arrangement.spacedBy(MaaDesignTokens.Spacing.xxs),
        ) {
            Text(
                text = option.label,
                style = labelStyle,
            )
            IconButton(
                onClick = { showHelpDialog = true },
                modifier = Modifier.size(MaaDesignTokens.IconSize.md),
            ) {
                Icon(
                    imageVector = MaaIcons.Help,
                    contentDescription = stringResource(helpSpec.contentDescriptionRes),
                    tint = MaterialTheme.colorScheme.primary,
                    modifier = Modifier.size(MaaDesignTokens.IconSize.sm),
                )
            }
        }
    }
    if (showHelpDialog) {
        AlertDialog(
            onDismissRequest = { showHelpDialog = false },
            icon = {
                Icon(
                    imageVector = MaaIcons.Help,
                    contentDescription = null,
                    tint = MaterialTheme.colorScheme.primary,
                )
            },
            title = { Text(stringResource(helpSpec.titleRes)) },
            text = {
                MaaMarkdown(
                    text = option.description.orEmpty(),
                    color = MaterialTheme.colorScheme.onSurfaceVariant,
                )
            },
            confirmButton = {
                TextButton(onClick = { showHelpDialog = false }) {
                    Text(stringResource(R.string.option_init_start_point_help_confirm))
                }
            },
        )
    }
}

@Composable
private fun SwitchEditor(
    option: OptionEditorState,
    locked: Boolean,
    onSetOption: (String, OptionValue) -> Unit,
) {
    val cases = option.standardSwitchCases()
    if (cases == null) {
        SelectEditor(option, locked, onSetOption)
        return
    }
    val helpSpec = optionHelpDialogSpec(option.name)
    if (helpSpec != null && !option.description.isNullOrBlank()) {
        HelpSwitchRow(
            option = option,
            cases = cases,
            helpSpec = helpSpec,
            labelStyle = optionLabelStyle(option.depth),
            locked = locked,
            onSetOption = onSetOption,
        )
        return
    }
    MaaLabeledControlRow(
        label = option.label,
        labelStyle = optionLabelStyle(option.depth),
        leading = option.icon?.let { { MaaPiIcon(it, optionIconSize(option.depth), null) } },
        trailing = { OptionSwitch(option, cases, locked, onSetOption) },
    )
}

@Composable
private fun CheckboxEditor(
    option: OptionEditorState,
    locked: Boolean,
    onSetOption: (String, OptionValue) -> Unit,
) {
    Column(verticalArrangement = Arrangement.spacedBy(MaaDesignTokens.Spacing.xs)) {
        OptionLabelRow(option)
        CheckboxCases(option, locked, onSetOption)
    }
}

@OptIn(ExperimentalLayoutApi::class)
@Composable
private fun CheckboxCases(
    option: OptionEditorState,
    locked: Boolean,
    onSetOption: (String, OptionValue) -> Unit,
) {
    Column(verticalArrangement = Arrangement.spacedBy(MaaDesignTokens.Spacing.xs)) {
        FlowRow(
            modifier = Modifier.fillMaxWidth(),
            horizontalArrangement = Arrangement.spacedBy(MaaDesignTokens.Spacing.xs),
            verticalArrangement = Arrangement.spacedBy(MaaDesignTokens.Spacing.xs),
        ) {
            val activeNames = option.activeCases.map { it.name }
            option.cases.forEach { case ->
                MaaChoiceChip(
                    label = case.label,
                    selected = case.active,
                    enabled = !locked && option.canToggle(case),
                    leading = case.icon?.let { { MaaPiIcon(it, MaaDesignTokens.IconSize.xs, null) } },
                    onClick = {
                        val updated = if (case.active) activeNames - case.name else activeNames + case.name
                        // emptyList() 合法，与 Unset 区分
                        onSetOption(option.name, OptionValue.MultipleCases(updated))
                    },
                )
            }
        }
        ActiveCaseDescriptionHint(
            activeCases = option.activeCases,
            showCaseLabel = option.activeCases.size > 1,
        )
        option.countRule?.let { rule ->
            Text(
                text = rule.asString(),
                style = MaterialTheme.typography.bodySmall,
                color = if (option.belowMinCount) {
                    MaterialTheme.colorScheme.error
                } else {
                    MaterialTheme.colorScheme.onSurfaceVariant
                },
            )
        }
    }
}

@Composable
private fun InputEditor(
    option: OptionEditorState,
    locked: Boolean,
    onSetOption: (String, OptionValue) -> Unit,
) {
    val helpSpec = optionHelpDialogSpec(option.name)
    Column(verticalArrangement = Arrangement.spacedBy(MaaDesignTokens.Spacing.sm)) {
        if (helpSpec != null && !option.description.isNullOrBlank()) {
            HelpTitleRow(
                option = option,
                helpSpec = helpSpec,
                labelStyle = optionLabelStyle(option.depth),
            )
        } else {
            OptionLabelRow(option)
        }
        InputFields(option, locked, onSetOption)
    }
}

@Composable
private fun InputFields(
    option: OptionEditorState,
    locked: Boolean,
    onSetOption: (String, OptionValue) -> Unit,
) {
    if (option.name == DAILY_NEIGHBOR_PLAN_OPTION) {
        DailyNeighborPlanEditor(
            option = option,
            locked = locked,
            onSetOption = onSetOption,
        )
        return
    }
    if (option.name == SHOP_BUY_ITEMS_LIST_OPTION) {
        ShopBuyListEditor(
            option = option,
            locked = locked,
            onSetOption = onSetOption,
        )
        return
    }
    if (option.name == CUSTOM_SEQ_STEPS_OPTION) {
        CustomSequenceOptionEditor(
            option = option,
            locked = locked,
            onSetOption = onSetOption,
        )
        return
    }
    if (isRecoveryMovementStepsOption(option.name)) {
        RecoveryMovementStepsEditor(
            option = option,
            locked = locked,
            onSetOption = onSetOption,
        )
        return
    }
    if (option.name == com.aliothmoon.maafw.cooking.COOKING_PLAN_OPTION) {
        CookingPlanEditor(
            option = option,
            locked = locked,
            onSetOption = onSetOption,
        )
        return
    }
    Column(verticalArrangement = Arrangement.spacedBy(MaaDesignTokens.Spacing.sm)) {
        option.inputs.forEach { field ->
            // 仅合法候选立即提交；UI 先拒，Builder 再验
            var text by remember(option.name, field.name, field.value) { mutableStateOf(field.value) }
            val valid = validateInputCandidate(field.pipelineType, field.verify, text)
            val supporting: String? = if (valid) {
                field.description
            } else {
                field.patternMessage ?: stringResource(R.string.option_input_invalid)
            }
            OutlinedTextField(
                value = text,
                onValueChange = { candidate ->
                    text = candidate
                    if (validateInputCandidate(field.pipelineType, field.verify, candidate)) {
                        val values = option.inputs.associate {
                            it.name to (if (it.name == field.name) candidate else it.value)
                        }
                        onSetOption(option.name, OptionValue.Inputs(values))
                    }
                },
                label = { Text(field.label) },
                // 同 ScheduleEditScreen：既无错误也无描述时必须传 null，
                // 否则空槽照样占一行高，一列输入框之间会撑出空带
                supportingText = supporting?.let { message -> { Text(message) } },
                isError = !valid,
                enabled = !locked,
                singleLine = true,
                visualTransformation = field.visualTransformation(),
                keyboardOptions = KeyboardOptions(keyboardType = field.keyboardType()),
                modifier = Modifier.fillMaxWidth(),
            )
        }
    }
}
