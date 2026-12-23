package com.aliothmoon.maafw.ui.stats

import androidx.compose.material3.MaterialTheme
import androidx.compose.runtime.Composable
import androidx.compose.ui.res.stringResource
import com.aliothmoon.maafw.R
import com.aliothmoon.maafw.stats.FishingSessionRecord
import com.aliothmoon.maafw.theme.MaaIcons
import com.aliothmoon.maafw.ui.components.MaaPromptDialog

@Composable
internal fun FishingStatsConfirmDialogs(
    showClearPickupDialog: Boolean,
    onDismissClearPickup: () -> Unit,
    onConfirmClearPickup: () -> Unit,
    showClearAllDialog: Boolean,
    onDismissClearAll: () -> Unit,
    onConfirmClearAll: () -> Unit,
    pendingDeleteDay: String?,
    onDismissDeleteDay: () -> Unit,
    onConfirmDeleteDay: (String) -> Unit,
    pendingDeleteSession: FishingSessionRecord?,
    onDismissDeleteSession: () -> Unit,
    onConfirmDeleteSession: (FishingSessionRecord) -> Unit,
) {
    if (showClearPickupDialog) {
        MaaPromptDialog(
            title = stringResource(R.string.pickup_clear_all_confirm_title),
            message = stringResource(R.string.pickup_clear_all_confirm_message),
            icon = MaaIcons.Delete,
            iconTint = MaterialTheme.colorScheme.error,
            titleColor = MaterialTheme.colorScheme.error,
            confirmText = stringResource(R.string.common_delete),
            dismissText = stringResource(R.string.dialog_cancel),
            dismissOnOutsideClick = true,
            onConfirm = onConfirmClearPickup,
            onDismissRequest = onDismissClearPickup,
        )
    }

    if (showClearAllDialog) {
        MaaPromptDialog(
            title = stringResource(R.string.fishing_stats_clear_all_title),
            message = stringResource(R.string.fishing_stats_clear_all_message),
            icon = MaaIcons.Delete,
            iconTint = MaterialTheme.colorScheme.error,
            titleColor = MaterialTheme.colorScheme.error,
            confirmText = stringResource(R.string.common_delete),
            dismissText = stringResource(R.string.dialog_cancel),
            dismissOnOutsideClick = true,
            onConfirm = onConfirmClearAll,
            onDismissRequest = onDismissClearAll,
        )
    }

    pendingDeleteDay?.let { targetDay ->
        MaaPromptDialog(
            title = stringResource(R.string.fishing_stats_clear_day_title),
            message = stringResource(R.string.fishing_stats_clear_day_message, targetDay),
            icon = MaaIcons.Delete,
            iconTint = MaterialTheme.colorScheme.error,
            titleColor = MaterialTheme.colorScheme.error,
            confirmText = stringResource(R.string.common_delete),
            dismissText = stringResource(R.string.dialog_cancel),
            dismissOnOutsideClick = true,
            onConfirm = { onConfirmDeleteDay(targetDay) },
            onDismissRequest = onDismissDeleteDay,
        )
    }

    pendingDeleteSession?.let { targetSession ->
        val modeLabel = stringResource(modeLabelRes(targetSession.fishingMode))
        val timeLabel = formatSessionTime(
            startedAtMs = targetSession.startedAtMs,
            endedAtMs = targetSession.endedAtMs,
            rolloverSplit = targetSession.rolloverSplit,
            singleDay = false,
        )
        MaaPromptDialog(
            title = stringResource(R.string.fishing_stats_clear_session_title),
            message = stringResource(R.string.fishing_stats_clear_session_message, modeLabel, timeLabel),
            icon = MaaIcons.Delete,
            iconTint = MaterialTheme.colorScheme.error,
            titleColor = MaterialTheme.colorScheme.error,
            confirmText = stringResource(R.string.common_delete),
            dismissText = stringResource(R.string.dialog_cancel),
            dismissOnOutsideClick = true,
            onConfirm = { onConfirmDeleteSession(targetSession) },
            onDismissRequest = onDismissDeleteSession,
        )
    }
}
