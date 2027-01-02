package com.aliothmoon.maafw.ui.tasks

import android.app.Activity
import android.content.Context
import android.content.ContextWrapper
import android.content.Intent
import android.provider.Settings
import android.widget.Toast
import androidx.core.net.toUri
import com.aliothmoon.maafw.R
import com.aliothmoon.maafw.diagnostics.DiagnosticAction
import com.aliothmoon.maafw.diagnostics.ObsErrorStrings
import com.aliothmoon.maafw.privileged.SystemPermission
import com.aliothmoon.maafw.privileged.SystemPermissionRequester
import com.aliothmoon.maafw.session.SessionIntent
import com.aliothmoon.maafw.session.TaskSurface
import com.aliothmoon.maafw.settings.search.SettingAnchors
import com.aliothmoon.maafw.telemetry.RunTaskDiagnostic
import com.aliothmoon.maafw.ui.calibration.CalibrationActivity
import timber.log.Timber

/**
 * 将封闭 [DiagnosticAction] 路由到应用内既有自愈动作、系统设置页或受信官网图文深链。
 */
internal fun dispatchDiagnosticAction(
    context: Context,
    action: DiagnosticAction,
    task: RunTaskDiagnostic,
    actionTarget: String,
    docSlug: String,
    isEnglish: Boolean,
    onIntent: (SessionIntent) -> Unit,
    onJumpSettingAnchor: (String) -> Unit,
    onOpenTaskOptions: (String) -> Unit,
    onExportLogs: () -> Unit,
    onDismissSheet: () -> Unit,
) {
    when (action) {
        DiagnosticAction.OPEN_SHIZUKU_AUTH -> {
            onDismissSheet()
            onIntent(SessionIntent.RequestRemoteAccess)
        }

        DiagnosticAction.SWITCH_BACKEND -> {
            onDismissSheet()
            onJumpSettingAnchor(actionTarget.ifBlank { SettingAnchors.BACKEND })
        }

        DiagnosticAction.OPEN_DEVELOPER_SETTINGS -> {
            openDeveloperSettings(context)
        }

        DiagnosticAction.OPEN_BATTERY_OPTIMIZATION -> {
            openBatteryOptimizationSettings(context)
        }

        DiagnosticAction.OPEN_CALIBRATION -> {
            onDismissSheet()
            CalibrationActivity.launch(context)
        }

        DiagnosticAction.JUMP_SETTING_INFERENCE -> {
            onDismissSheet()
            onJumpSettingAnchor(actionTarget.ifBlank { SettingAnchors.AI_INFERENCE_EP })
        }

        DiagnosticAction.JUMP_SETTING_DISPLAY -> {
            onDismissSheet()
            onJumpSettingAnchor(actionTarget.ifBlank { SettingAnchors.RESOLUTION })
        }

        DiagnosticAction.JUMP_TASK_OPTIONS -> {
            onDismissSheet()
            onOpenTaskOptions(actionTarget.ifBlank { task.taskId })
        }

        DiagnosticAction.REVERIFY_RESOURCES -> {
            onDismissSheet()
            onIntent(SessionIntent.ReinstallPi)
        }

        DiagnosticAction.EXPORT_DIAG_BUNDLE -> {
            onExportLogs()
        }

        DiagnosticAction.OPEN_OFFICIAL_DOC -> {
            openOfficialErrorGuide(
                context = context,
                docSlug = docSlug,
                errorCode = task.errorCode.orEmpty(),
                isEnglish = isEnglish,
            )
        }

        DiagnosticAction.RETRY_RUN -> {
            onDismissSheet()
            onIntent(SessionIntent.Start(surface = TaskSurface.InApp))
        }

        DiagnosticAction.NONE -> Unit
    }
}

/** 使用 Kotlin 端受信官方白名单域名打开错误码图文排障页，严守资源包无外链红线。 */
internal fun openOfficialErrorGuide(
    context: Context,
    docSlug: String,
    errorCode: String,
    isEnglish: Boolean,
) {
    val url = ObsErrorStrings.buildOfficialDocUrl(
        docSlug = docSlug,
        errorCode = errorCode,
        isEnglish = isEnglish,
    )
    val launched = runCatching {
        val intent = Intent(Intent.ACTION_VIEW, url.toUri()).addFlags(Intent.FLAG_ACTIVITY_NEW_TASK)
        context.startActivity(intent)
        true
    }.onFailure { err ->
        Timber.w(err, "Failed to open official troubleshooting guide: %s", url)
    }.getOrDefault(false)
    if (!launched) {
        Toast.makeText(context, R.string.diag_open_browser_failed, Toast.LENGTH_SHORT).show()
    }
}

private fun openDeveloperSettings(context: Context) {
    val actions = listOf(
        Settings.ACTION_APPLICATION_DEVELOPMENT_SETTINGS,
        Settings.ACTION_SETTINGS,
    )
    for (action in actions) {
        val ok = runCatching {
            val intent = Intent(action).addFlags(Intent.FLAG_ACTIVITY_NEW_TASK)
            context.startActivity(intent)
            true
        }.onFailure { err ->
            Timber.w(err, "Failed to open settings action=%s", action)
        }.getOrDefault(false)
        if (ok) return
    }
    Toast.makeText(context, R.string.diag_action_open_settings_failed, Toast.LENGTH_SHORT).show()
}

private fun openBatteryOptimizationSettings(context: Context) {
    val activity = context.unwrapActivity()
    if (activity != null &&
        SystemPermissionRequester.openFallbackSettings(activity, SystemPermission.BatteryWhitelist)
    ) {
        return
    }
    val fallbacks = listOf(
        Intent(Settings.ACTION_IGNORE_BATTERY_OPTIMIZATION_SETTINGS),
        Intent(Settings.ACTION_APPLICATION_DETAILS_SETTINGS, "package:${context.packageName}".toUri()),
    )
    for (intent in fallbacks) {
        val ok = runCatching {
            context.startActivity(intent.addFlags(Intent.FLAG_ACTIVITY_NEW_TASK))
            true
        }.onFailure { err ->
            Timber.w(err, "Failed to open battery optimization settings: %s", intent.action)
        }.getOrDefault(false)
        if (ok) return
    }
    Toast.makeText(context, R.string.diag_action_open_settings_failed, Toast.LENGTH_SHORT).show()
}

private tailrec fun Context.unwrapActivity(): Activity? = when (this) {
    is Activity -> this
    is ContextWrapper -> baseContext.unwrapActivity()
    else -> null
}
