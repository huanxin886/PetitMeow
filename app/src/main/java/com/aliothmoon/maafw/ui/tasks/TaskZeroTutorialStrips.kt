package com.aliothmoon.maafw.ui.tasks

import androidx.compose.foundation.BorderStroke
import androidx.compose.foundation.horizontalScroll
import androidx.compose.foundation.layout.Arrangement
import androidx.compose.foundation.layout.Row
import androidx.compose.foundation.layout.fillMaxWidth
import androidx.compose.foundation.layout.padding
import androidx.compose.foundation.layout.size
import androidx.compose.foundation.rememberScrollState
import androidx.compose.foundation.shape.RoundedCornerShape
import androidx.compose.material.icons.Icons
import androidx.compose.material.icons.outlined.AutoAwesome
import androidx.compose.material.icons.outlined.Build
import androidx.compose.material.icons.outlined.Thermostat
import androidx.compose.material3.FilterChip
import androidx.compose.material3.Icon
import androidx.compose.material3.MaterialTheme
import androidx.compose.material3.Surface
import androidx.compose.material3.Text
import androidx.compose.material3.TextButton
import androidx.compose.runtime.Composable
import androidx.compose.runtime.getValue
import androidx.compose.runtime.remember
import androidx.compose.ui.Alignment
import androidx.compose.ui.Modifier
import androidx.compose.ui.text.font.FontWeight
import androidx.compose.ui.text.style.TextOverflow
import androidx.compose.ui.unit.dp
import androidx.lifecycle.compose.collectAsStateWithLifecycle
import androidx.compose.ui.res.stringResource
import com.aliothmoon.maafw.R
import com.aliothmoon.maafw.domain.labelRes
import com.aliothmoon.maafw.runner.LiveThermalStatusBus
import com.aliothmoon.maafw.session.SessionIntent
import com.aliothmoon.maafw.session.SessionUiState
import com.aliothmoon.maafw.theme.MaaDesignTokens
import io.github.huanxin886.petitmeow.core.ops.ThermalTier
import java.util.Locale

/**
 * Progressive-disclosure readiness & thermal strip:
 * stays completely invisible when permissions and temperature are healthy,
 * surfacing a single inline one-tap repair or thermal status bar only when action/attention applies.
 */
@Composable
internal fun SilentReadinessAndThermalStrip(
    state: SessionUiState,
    onIntent: (SessionIntent) -> Unit,
    modifier: Modifier = Modifier,
) {
    val thermalSnap by LiveThermalStatusBus.state.collectAsStateWithLifecycle()
    val needPermissionFix = !state.remoteAccessGranted
    val thermalAlert = thermalSnap.tier != ThermalTier.NORMAL && thermalSnap.temperatureCelsius != null

    if (!needPermissionFix && !thermalAlert) return

    val isCritical = thermalSnap.tier == ThermalTier.CRITICAL_PAUSE
    val containerColor = when {
        isCritical -> MaterialTheme.colorScheme.errorContainer
        needPermissionFix -> MaterialTheme.colorScheme.secondaryContainer
        else -> MaterialTheme.colorScheme.tertiaryContainer
    }
    val contentColor = when {
        isCritical -> MaterialTheme.colorScheme.onErrorContainer
        needPermissionFix -> MaterialTheme.colorScheme.onSecondaryContainer
        else -> MaterialTheme.colorScheme.onTertiaryContainer
    }

    Surface(
        modifier = modifier.fillMaxWidth(),
        shape = RoundedCornerShape(MaaDesignTokens.CornerRadius.card),
        color = containerColor,
        border = BorderStroke(MaaDesignTokens.Separator.thickness, contentColor.copy(alpha = 0.25f)),
    ) {
        Row(
            modifier = Modifier
                .fillMaxWidth()
                .padding(horizontal = MaaDesignTokens.Spacing.md, vertical = 4.dp),
            verticalAlignment = Alignment.CenterVertically,
            horizontalArrangement = Arrangement.spacedBy(MaaDesignTokens.Spacing.xs),
        ) {
            Icon(
                imageVector = if (needPermissionFix) Icons.Outlined.Build else Icons.Outlined.Thermostat,
                contentDescription = null,
                tint = contentColor,
                modifier = Modifier.size(MaaDesignTokens.IconSize.sm),
            )
            val backendName = stringResource(state.remoteAccess.configuredBackend.labelRes)
            val statusText = when {
                needPermissionFix -> stringResource(R.string.tasks_readiness_permission_needed, backendName)
                isCritical -> stringResource(
                    R.string.tasks_thermal_strip_critical,
                    String.format(Locale.US, "%.1f", thermalSnap.temperatureCelsius ?: 45.0f),
                )
                else -> stringResource(
                    R.string.tasks_thermal_strip_throttle,
                    String.format(Locale.US, "%.1f", thermalSnap.temperatureCelsius ?: 42.0f),
                )
            }
            Text(
                text = statusText,
                style = MaterialTheme.typography.labelMedium,
                color = contentColor,
                maxLines = 1,
                overflow = TextOverflow.Ellipsis,
                modifier = Modifier.weight(1f),
            )
            if (needPermissionFix) {
                TextButton(
                    onClick = { onIntent(SessionIntent.RequestRemoteAccess) },
                    enabled = !state.remoteAccessGranting,
                ) {
                    Text(
                        text = stringResource(
                            if (state.remoteAccessGranting) {
                                R.string.tasks_readiness_granting
                            } else {
                                R.string.tasks_readiness_one_tap_fix
                            },
                        ),
                        style = MaterialTheme.typography.labelMedium,
                        fontWeight = FontWeight.SemiBold,
                        color = contentColor,
                    )
                }
            }
        }
    }
}

/**
 * One-tap PI V2 preset scenario bar (`resource/interface.json` `preset[]`):
 * switches to an existing matching configuration or creates it immediately with remembered task options.
 */
@Composable
internal fun QuickScenarioPresetStrip(
    state: SessionUiState,
    locked: Boolean,
    onIntent: (SessionIntent) -> Unit,
    modifier: Modifier = Modifier,
) {
    val applicableTemplates = remember(state.templates) {
        state.templates.filter { it.applicable }
    }
    if (applicableTemplates.isEmpty()) return

    val activeName = state.activeConfiguration?.name.orEmpty()
    Row(
        modifier = modifier
            .fillMaxWidth()
            .horizontalScroll(rememberScrollState()),
        verticalAlignment = Alignment.CenterVertically,
        horizontalArrangement = Arrangement.spacedBy(MaaDesignTokens.Spacing.xs),
    ) {
        Icon(
            imageVector = Icons.Outlined.AutoAwesome,
            contentDescription = null,
            tint = MaterialTheme.colorScheme.primary,
            modifier = Modifier.size(MaaDesignTokens.IconSize.sm),
        )
        for (resolved in applicableTemplates) {
            val tpl = resolved.template
            val label = tpl.label.ifBlank { tpl.name }
            val existing = state.configurationList.firstOrNull { it.name == label || it.name == tpl.name }
            val isSelected = activeName == label || activeName == tpl.name
            FilterChip(
                selected = isSelected,
                enabled = !locked,
                onClick = {
                    if (existing != null) {
                        if (!existing.isActive) {
                            onIntent(SessionIntent.SelectConfiguration(existing.id))
                        }
                    } else {
                        onIntent(
                            SessionIntent.CreateFromTemplate(
                                templateName = tpl.name,
                                configurationName = label,
                            ),
                        )
                    }
                },
                label = {
                    Text(
                        text = label,
                        style = MaterialTheme.typography.labelMedium,
                        maxLines = 1,
                    )
                },
            )
        }
    }
}
