package com.aliothmoon.maafw.ui.calibration

import androidx.compose.foundation.layout.Arrangement
import androidx.compose.foundation.layout.Column
import androidx.compose.foundation.layout.fillMaxWidth
import androidx.compose.foundation.rememberScrollState
import androidx.compose.foundation.verticalScroll
import androidx.compose.material3.AlertDialog
import androidx.compose.material3.HorizontalDivider
import androidx.compose.material3.MaterialTheme
import androidx.compose.material3.OutlinedTextField
import androidx.compose.material3.Text
import androidx.compose.material3.TextButton
import androidx.compose.runtime.Composable
import androidx.compose.ui.Modifier
import androidx.compose.ui.res.stringResource
import androidx.compose.ui.text.font.FontWeight
import androidx.compose.ui.unit.dp
import com.aliothmoon.maafw.R
import com.aliothmoon.maafw.calibration.AutoCalibrationResult
import java.util.Locale
import kotlin.math.roundToInt

@Composable
internal fun ResetAllConfirmDialog(
    totalSlots: Int,
    modifiedCount: Int,
    onConfirm: () -> Unit,
    onDismiss: () -> Unit,
) {
    AlertDialog(
        onDismissRequest = onDismiss,
        title = { Text(stringResource(R.string.cal_reset_all_dialog_title)) },
        text = {
            Text(
                text = stringResource(R.string.cal_reset_all_dialog_message, totalSlots, modifiedCount),
                style = MaterialTheme.typography.bodyMedium,
            )
        },
        confirmButton = {
            TextButton(onClick = onConfirm) {
                Text(stringResource(R.string.cal_reset_all_confirm))
            }
        },
        dismissButton = {
            TextButton(onClick = onDismiss) {
                Text(stringResource(R.string.dialog_cancel))
            }
        },
    )
}

@Composable
internal fun CropTemplateDialog(
    cropRelPath: String,
    onPathChange: (String) -> Unit,
    onConfirm: () -> Unit,
    onDismiss: () -> Unit,
) {
    AlertDialog(
        onDismissRequest = onDismiss,
        title = { Text(stringResource(R.string.cal_crop_dialog_title)) },
        text = {
            Column(verticalArrangement = Arrangement.spacedBy(8.dp)) {
                Text(
                    text = stringResource(R.string.cal_crop_dialog_hint),
                    style = MaterialTheme.typography.bodySmall,
                )
                OutlinedTextField(
                    value = cropRelPath,
                    onValueChange = onPathChange,
                    singleLine = true,
                    modifier = Modifier.fillMaxWidth(),
                )
            }
        },
        confirmButton = {
            TextButton(onClick = onConfirm) {
                Text(stringResource(R.string.common_save))
            }
        },
        dismissButton = {
            TextButton(onClick = onDismiss) {
                Text(stringResource(R.string.dialog_cancel))
            }
        },
    )
}

@Composable
internal fun AutoCalibrationPreviewDialog(
    preview: AutoCalibrationResult,
    onConfirm: () -> Unit,
    onDismiss: () -> Unit,
) {
    val confidencePct = (preview.confidence * 100.0).roundToInt().coerceIn(0, 100)
    val scaleText = String.format(Locale.ROOT, "%.4f", preview.uiScale)
    val residualText = String.format(Locale.ROOT, "%.2f", preview.rmsResidualPx)
    val lowConfidence = preview.landmarks.size < 2 || preview.confidence < 0.5

    AlertDialog(
        onDismissRequest = onDismiss,
        title = { Text(stringResource(R.string.cal_auto_dialog_title)) },
        text = {
            Column(
                modifier = Modifier.verticalScroll(rememberScrollState()),
                verticalArrangement = Arrangement.spacedBy(6.dp),
            ) {
                Text(
                    text = stringResource(R.string.cal_auto_dialog_hint),
                    style = MaterialTheme.typography.bodySmall,
                    color = MaterialTheme.colorScheme.onSurfaceVariant,
                )
                HorizontalDivider()
                Text(
                    text = stringResource(R.string.cal_auto_metric_scale, scaleText),
                    style = MaterialTheme.typography.bodyMedium,
                    fontWeight = FontWeight.Medium,
                )
                Text(
                    text = stringResource(R.string.cal_auto_metric_insets, preview.insetLeftPx, preview.insetRightPx),
                    style = MaterialTheme.typography.bodyMedium,
                )
                Text(
                    text = stringResource(R.string.cal_auto_metric_confidence, confidencePct, preview.landmarks.size),
                    style = MaterialTheme.typography.bodyMedium,
                )
                Text(
                    text = stringResource(R.string.cal_auto_metric_residual, residualText),
                    style = MaterialTheme.typography.bodyMedium,
                )
                if (preview.residualsPx.isNotEmpty()) {
                    val detail = preview.residualsPx.entries.joinToString(" · ") { (slot, err) ->
                        String.format(Locale.ROOT, "%s: %.2f px", slot, err)
                    }
                    Text(
                        text = detail,
                        style = MaterialTheme.typography.labelSmall,
                        color = MaterialTheme.colorScheme.onSurfaceVariant,
                    )
                }
                if (lowConfidence) {
                    Text(
                        text = stringResource(R.string.cal_auto_low_confidence),
                        style = MaterialTheme.typography.bodySmall,
                        color = MaterialTheme.colorScheme.error,
                    )
                }
            }
        },
        confirmButton = {
            TextButton(onClick = onConfirm) {
                Text(stringResource(R.string.cal_auto_apply_save))
            }
        },
        dismissButton = {
            TextButton(onClick = onDismiss) {
                Text(stringResource(R.string.dialog_cancel))
            }
        },
    )
}
