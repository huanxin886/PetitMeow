package com.aliothmoon.maafw.ui.notification

import androidx.compose.animation.AnimatedVisibility
import androidx.compose.foundation.layout.Arrangement
import androidx.compose.foundation.layout.Column
import androidx.compose.foundation.layout.fillMaxWidth
import androidx.compose.foundation.layout.padding
import androidx.compose.foundation.shape.RoundedCornerShape
import androidx.compose.material3.HorizontalDivider
import androidx.compose.material3.MaterialTheme
import androidx.compose.material3.Surface
import androidx.compose.material3.Text
import androidx.compose.runtime.Composable
import androidx.compose.runtime.LaunchedEffect
import androidx.compose.runtime.getValue
import androidx.compose.runtime.mutableStateOf
import androidx.compose.runtime.remember
import androidx.compose.runtime.saveable.rememberSaveable
import androidx.compose.runtime.setValue
import androidx.compose.ui.Modifier
import androidx.compose.ui.focus.onFocusChanged
import androidx.compose.ui.res.stringResource
import androidx.compose.ui.text.font.FontFamily
import androidx.compose.ui.text.font.FontWeight
import com.aliothmoon.maafw.R
import com.aliothmoon.maafw.notification.NotificationEventBridge
import com.aliothmoon.maafw.notification.NotificationIntent
import com.aliothmoon.maafw.notification.NotificationUiState
import com.aliothmoon.maafw.theme.MaaDesignTokens
import com.aliothmoon.maafw.theme.MaaTheme
import com.aliothmoon.maafw.ui.components.ITextField
import com.aliothmoon.maafw.ui.components.MaaCard
import com.aliothmoon.maafw.ui.components.MaaFieldLabel
import com.aliothmoon.maafw.ui.components.MaaOutlinedButton
import com.aliothmoon.maafw.ui.components.MaaSingleChoiceFlow
import io.github.huanxin886.petitmeow.core.notification.NotificationTemplatePreset
import io.github.huanxin886.petitmeow.core.notification.TaskNotificationTemplateEngine

private const val MAX_BRAND_LENGTH = 32
internal const val MAX_CUSTOM_TITLE_TEMPLATE_LENGTH = 256
internal const val MAX_CUSTOM_BODY_TEMPLATE_LENGTH = 4_000

/**
 * 通用通知模板配置卡：预设切换、品牌名（`{brand}`）自定义、自定义占位符模板编辑与实时预览。
 *
 * 三个文本框统一采用聚焦门控本地草稿（聚焦期间不接受异步 DataStore 回写覆盖），消除快输回滚竞态。
 */
@Composable
internal fun NotificationTemplateCard(
    state: NotificationUiState,
    onIntent: (NotificationIntent) -> Unit,
) {
    val template = state.unifiedPolicy.template
    val persistedBrand = template.effectiveBrand()

    var brandDraft by rememberSaveable { mutableStateOf(persistedBrand) }
    var brandFocused by remember { mutableStateOf(false) }
    LaunchedEffect(persistedBrand, brandFocused) {
        if (!brandFocused) {
            val draftNormalized = brandDraft.trim().take(MAX_BRAND_LENGTH)
                .ifEmpty { TaskNotificationTemplateEngine.DEFAULT_BRAND }
            if (draftNormalized != persistedBrand) {
                brandDraft = persistedBrand
            }
        }
    }

    var titleDraft by rememberSaveable { mutableStateOf(template.customTitleTemplate) }
    var titleFocused by remember { mutableStateOf(false) }
    LaunchedEffect(template.customTitleTemplate, titleFocused) {
        if (!titleFocused && titleDraft != template.customTitleTemplate) {
            titleDraft = template.customTitleTemplate
        }
    }

    var bodyDraft by rememberSaveable { mutableStateOf(template.customBodyTemplate) }
    var bodyFocused by remember { mutableStateOf(false) }
    LaunchedEffect(template.customBodyTemplate, bodyFocused) {
        if (!bodyFocused && bodyDraft != template.customBodyTemplate) {
            bodyDraft = template.customBodyTemplate
        }
    }

    val presetSummary = presetLabel(template.preset)
    val previewTimestampMs = remember { System.currentTimeMillis() }

    MaaCard(
        title = stringResource(R.string.notification_section_template),
        collapsible = true,
        initiallyExpanded = template.preset == NotificationTemplatePreset.CUSTOM,
        summary = presetSummary,
    ) {
        MaaFieldLabel(stringResource(R.string.notification_template_preset_label))
        MaaSingleChoiceFlow(
            options = NotificationTemplatePreset.entries.map { preset -> preset to presetLabel(preset) },
            selected = template.preset,
            onSelect = { preset ->
                onIntent(
                    NotificationIntent.UpdateUnifiedPolicy { policy ->
                        policy.copy(template = policy.template.copy(preset = preset))
                    },
                )
            },
        )

        ITextField(
            value = brandDraft,
            onValueChange = { raw ->
                val capped = raw.take(MAX_BRAND_LENGTH)
                brandDraft = capped
                val normalized = capped.trim().ifEmpty { TaskNotificationTemplateEngine.DEFAULT_BRAND }
                onIntent(
                    NotificationIntent.UpdateUnifiedPolicy { policy ->
                        policy.copy(template = policy.template.copy(brand = normalized))
                    },
                )
            },
            modifier = Modifier.onFocusChanged { brandFocused = it.isFocused },
            label = stringResource(R.string.notification_template_brand_label),
            placeholder = TaskNotificationTemplateEngine.DEFAULT_BRAND,
            singleLine = true,
        )
        Text(
            text = stringResource(R.string.notification_template_brand_hint),
            style = MaterialTheme.typography.bodySmall,
            color = MaterialTheme.colorScheme.onSurfaceVariant,
        )

        AnimatedVisibility(visible = template.preset == NotificationTemplatePreset.CUSTOM) {
            Column(verticalArrangement = Arrangement.spacedBy(MaaDesignTokens.Spacing.sm)) {
                ITextField(
                    value = titleDraft,
                    onValueChange = { raw ->
                        val capped = raw.take(MAX_CUSTOM_TITLE_TEMPLATE_LENGTH)
                        titleDraft = capped
                        onIntent(
                            NotificationIntent.UpdateUnifiedPolicy { policy ->
                                policy.copy(template = policy.template.copy(customTitleTemplate = capped))
                            },
                        )
                    },
                    modifier = Modifier.onFocusChanged { titleFocused = it.isFocused },
                    label = stringResource(R.string.notification_template_custom_title_label),
                    placeholder = TaskNotificationTemplateEngine.DEFAULT_TITLE_TEMPLATE,
                    singleLine = true,
                )

                ITextField(
                    value = bodyDraft,
                    onValueChange = { raw ->
                        val capped = raw.take(MAX_CUSTOM_BODY_TEMPLATE_LENGTH)
                        bodyDraft = capped
                        onIntent(
                            NotificationIntent.UpdateUnifiedPolicy { policy ->
                                policy.copy(template = policy.template.copy(customBodyTemplate = capped))
                            },
                        )
                    },
                    modifier = Modifier.onFocusChanged { bodyFocused = it.isFocused },
                    label = stringResource(R.string.notification_template_custom_body_label),
                    placeholder = TaskNotificationTemplateEngine.DEFAULT_BODY_TEMPLATE,
                    singleLine = false,
                )

                Text(
                    text = stringResource(R.string.notification_template_placeholders_hint),
                    style = MaterialTheme.typography.bodySmall,
                    color = MaterialTheme.colorScheme.onSurfaceVariant,
                )

                MaaOutlinedButton(
                    onClick = {
                        titleDraft = TaskNotificationTemplateEngine.DEFAULT_TITLE_TEMPLATE
                        bodyDraft = TaskNotificationTemplateEngine.DEFAULT_BODY_TEMPLATE
                        onIntent(
                            NotificationIntent.UpdateUnifiedPolicy { policy ->
                                policy.copy(
                                    template = policy.template.copy(
                                        customTitleTemplate = TaskNotificationTemplateEngine.DEFAULT_TITLE_TEMPLATE,
                                        customBodyTemplate = TaskNotificationTemplateEngine.DEFAULT_BODY_TEMPLATE,
                                    ),
                                )
                            },
                        )
                    },
                    modifier = Modifier.fillMaxWidth(),
                ) {
                    Text(stringResource(R.string.notification_template_reset_default))
                }
            }
        }

        HorizontalDivider(color = MaterialTheme.colorScheme.outlineVariant)

        val sampleTitle = stringResource(R.string.notification_template_preview_sample_title)
        val sampleSummary = stringResource(R.string.notification_template_preview_sample_summary)
        val sampleProfile = stringResource(R.string.notification_template_preview_sample_profile)
        val sampleTask = stringResource(R.string.notification_template_preview_sample_task)
        val sampleStatus = stringResource(R.string.notification_report_status_success)

        val previewConfig = remember(template.preset, brandDraft, titleDraft, bodyDraft) {
            template.copy(
                brand = brandDraft.trim().take(MAX_BRAND_LENGTH)
                    .ifEmpty { TaskNotificationTemplateEngine.DEFAULT_BRAND },
                customTitleTemplate = titleDraft,
                customBodyTemplate = bodyDraft,
            )
        }
        val previewDoc = remember(
            previewConfig,
            sampleTitle,
            sampleSummary,
            sampleProfile,
            sampleTask,
            sampleStatus,
            previewTimestampMs,
        ) {
            NotificationEventBridge.renderLivePreview(
                templateConfig = previewConfig,
                sampleTitle = sampleTitle,
                sampleSummary = sampleSummary,
                sampleProfile = sampleProfile,
                sampleTaskName = sampleTask,
                sampleStatusLabel = sampleStatus,
                nowMs = previewTimestampMs,
            )
        }

        MaaFieldLabel(stringResource(R.string.notification_template_preview_title))
        Surface(
            modifier = Modifier.fillMaxWidth(),
            shape = RoundedCornerShape(MaaTheme.style.radii.button),
            color = MaterialTheme.colorScheme.surfaceContainerLow,
        ) {
            Column(
                modifier = Modifier.padding(MaaDesignTokens.Spacing.md),
                verticalArrangement = Arrangement.spacedBy(MaaDesignTokens.Spacing.xs),
            ) {
                Text(
                    text = previewDoc.title,
                    style = MaterialTheme.typography.titleSmall,
                    fontWeight = FontWeight.SemiBold,
                    color = MaterialTheme.colorScheme.onSurface,
                )
                Text(
                    text = previewDoc.plainBody,
                    style = MaterialTheme.typography.bodySmall.copy(fontFamily = FontFamily.Monospace),
                    color = MaterialTheme.colorScheme.onSurfaceVariant,
                )
            }
        }
    }
}

@Composable
private fun presetLabel(preset: NotificationTemplatePreset): String = when (preset) {
    NotificationTemplatePreset.DEFAULT -> stringResource(R.string.notification_template_preset_default)
    NotificationTemplatePreset.COMPACT -> stringResource(R.string.notification_template_preset_compact)
    NotificationTemplatePreset.DETAILED -> stringResource(R.string.notification_template_preset_detailed)
    NotificationTemplatePreset.CUSTOM -> stringResource(R.string.notification_template_preset_custom)
}
