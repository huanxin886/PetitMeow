package com.aliothmoon.maafw.ui.logs

import android.content.Intent
import androidx.activity.compose.rememberLauncherForActivityResult
import androidx.activity.result.contract.ActivityResultContracts
import androidx.compose.foundation.layout.Arrangement
import androidx.compose.foundation.layout.Column
import androidx.compose.foundation.layout.Row
import androidx.compose.foundation.layout.fillMaxWidth
import androidx.compose.foundation.layout.padding
import androidx.compose.foundation.layout.size
import androidx.compose.material.icons.Icons
import androidx.compose.material.icons.outlined.Inventory2
import androidx.compose.material.icons.outlined.Save
import androidx.compose.material.icons.outlined.Share
import androidx.compose.material3.Icon
import androidx.compose.material3.MaterialTheme
import androidx.compose.material3.Text
import androidx.compose.runtime.Composable
import androidx.compose.runtime.getValue
import androidx.compose.runtime.mutableStateOf
import androidx.compose.runtime.remember
import androidx.compose.runtime.rememberCoroutineScope
import androidx.compose.runtime.setValue
import androidx.compose.ui.Alignment
import androidx.compose.ui.Modifier
import androidx.compose.ui.graphics.vector.ImageVector
import androidx.compose.ui.platform.LocalContext
import androidx.compose.ui.res.stringResource
import com.aliothmoon.maafw.R
import com.aliothmoon.maafw.log.LogExportService
import com.aliothmoon.maafw.theme.MaaDesignTokens
import com.aliothmoon.maafw.ui.components.MaaModalSheet
import com.aliothmoon.maafw.ui.components.MaaSheetHeader
import com.aliothmoon.maafw.ui.components.maaClickable
import io.github.huanxin886.petitmeow.core.logging.AuthoritativeRunSnapshot
import io.github.huanxin886.petitmeow.core.logging.DiagnosticExportScope
import io.github.huanxin886.petitmeow.core.logging.RunProgressAggregator
import io.github.huanxin886.petitmeow.core.logging.SessionOutcome
import kotlinx.coroutines.CancellationException
import kotlinx.coroutines.launch
import org.koin.compose.koinInject
import timber.log.Timber

/**
 * 根据当前权威快照解析默认导出范围：
 * - 尚未发起任何运行会话（`executionId == null`）时选择 [DiagnosticExportScope.AuthAndBoot]，
 *   确保未点过“开始任务”也能导出授权与启动诊断包；
 * - 最近一次会话存在失败/中断时优先导出 [DiagnosticExportScope.LatestFailure]；
 * - 其余场景导出 [DiagnosticExportScope.CurrentRun]。
 */
internal fun resolveDefaultDiagnosticExportScope(
    snapshot: AuthoritativeRunSnapshot?,
): DiagnosticExportScope {
    if (snapshot == null || snapshot.executionId.isNullOrBlank()) {
        return DiagnosticExportScope.AuthAndBoot
    }
    return when (snapshot.sessionOutcome) {
        SessionOutcome.FAILED,
        SessionOutcome.COMPLETED_WITH_FAILURES,
        SessionOutcome.INTERRUPTED,
        -> DiagnosticExportScope.LatestFailure

        else -> DiagnosticExportScope.CurrentRun
    }
}

/**
 * 导出日志：sheet 显隐、SAF 选位置、分享 Intent、重复点击保护
 *
 * 必须无条件挂在调用方的组合顶层——`rememberLauncherForActivityResult` 的注册要稳定，
 * 跟着 sheet 的显隐一起装卸的话，回调回来时注册已经没了
 *
 * 反馈经 [onMessage] 交给调用方：提示该显示在哪（snackbar / toast）由承载它的那一层决定
 */
@Composable
fun LogExportController(
    visible: Boolean,
    onDismiss: () -> Unit,
    onMessage: (String) -> Unit,
    service: LogExportService = koinInject(),
    @Suppress("UNUSED_PARAMETER") progressAggregator: RunProgressAggregator = koinInject(),
) {
    val context = LocalContext.current
    val scope = rememberCoroutineScope()
    var busy by remember { mutableStateOf(false) }

    // 模板组合期取、回调里再填参：LocalContext.current 不随 Configuration 失效，切了语言还是旧的
    val savedFormat = stringResource(R.string.log_export_saved)
    val runningText = stringResource(R.string.log_export_running)
    val failedText = stringResource(R.string.log_export_failed)
    val chooserTitle = stringResource(R.string.log_export_title)

    val saveLauncher = rememberLauncherForActivityResult(
        contract = ActivityResultContracts.CreateDocument(MIME_ZIP),
    ) { uri ->
        if (uri == null) {
            busy = false
            return@rememberLauncherForActivityResult
        }
        scope.launch {
            try {
                val exportScope = service.resolveDefaultScope()
                val name = service.exportDiagnosticTo(uri, exportScope)
                onMessage(name?.let { savedFormat.format(it) } ?: failedText)
            } catch (e: CancellationException) {
                throw e
            } catch (t: Throwable) {
                Timber.w(t, "save diagnostic archive failed")
                onMessage(failedText)
            } finally {
                busy = false
            }
        }
    }

    val saveAllLauncher = rememberLauncherForActivityResult(
        contract = ActivityResultContracts.CreateDocument(MIME_ZIP),
    ) { uri ->
        if (uri == null) {
            busy = false
            return@rememberLauncherForActivityResult
        }
        scope.launch {
            try {
                val name = service.exportFullLogsTo(uri)
                onMessage(name?.let { savedFormat.format(it) } ?: failedText)
            } catch (e: CancellationException) {
                throw e
            } catch (t: Throwable) {
                Timber.w(t, "save full logs archive failed")
                onMessage(failedText)
            } finally {
                busy = false
            }
        }
    }

    if (!visible) return

    MaaModalSheet(onDismiss = onDismiss) { modifier ->
        Column(modifier = modifier) {
            MaaSheetHeader(title = stringResource(R.string.log_export_title), onClose = onDismiss)
            ExportAction(
                label = stringResource(R.string.log_export_share),
                icon = Icons.Outlined.Share,
                onClick = {
                    onDismiss()
                    if (busy) return@ExportAction
                    busy = true
                    onMessage(runningText)
                    scope.launch {
                        try {
                            val exportScope = service.resolveDefaultScope()
                            val intent = service.shareDiagnosticIntent(exportScope)
                            if (intent == null) {
                                onMessage(failedText)
                            } else {
                                context.startActivity(Intent.createChooser(intent, chooserTitle))
                            }
                        } catch (e: CancellationException) {
                            throw e
                        } catch (t: Throwable) {
                            Timber.w(t, "share diagnostic archive failed")
                            onMessage(failedText)
                        } finally {
                            busy = false
                        }
                    }
                },
            )
            ExportAction(
                label = stringResource(R.string.log_export_save),
                icon = Icons.Outlined.Save,
                onClick = {
                    onDismiss()
                    if (busy) return@ExportAction
                    busy = true
                    onMessage(runningText)
                    scope.launch {
                        try {
                            val exportScope = service.resolveDefaultScope()
                            // 打包推迟到用户选完位置：选一半退出去就白打了；无 SAF 处理器时兜底解锁 busy
                            saveLauncher.launch(service.suggestedDiagnosticFileName(exportScope))
                        } catch (e: CancellationException) {
                            busy = false
                            throw e
                        } catch (t: Throwable) {
                            Timber.w(t, "launch document picker for diagnostic export failed")
                            busy = false
                            onMessage(failedText)
                        }
                    }
                },
            )
            ExportAction(
                label = stringResource(R.string.log_export_save_all),
                icon = Icons.Outlined.Inventory2,
                onClick = {
                    onDismiss()
                    if (busy) return@ExportAction
                    busy = true
                    onMessage(runningText)
                    try {
                        saveAllLauncher.launch(service.suggestedFileName())
                    } catch (t: Throwable) {
                        Timber.w(t, "launch document picker for full logs export failed")
                        busy = false
                        onMessage(failedText)
                    }
                },
            )
        }
    }
}

@Composable
private fun ExportAction(label: String, icon: ImageVector, onClick: () -> Unit) {
    Row(
        modifier = Modifier
            .fillMaxWidth()
            .maaClickable(onClick = onClick)
            .padding(vertical = MaaDesignTokens.Spacing.md),
        verticalAlignment = Alignment.CenterVertically,
        horizontalArrangement = Arrangement.spacedBy(MaaDesignTokens.Spacing.md),
    ) {
        Icon(
            imageVector = icon,
            contentDescription = null,
            tint = MaterialTheme.colorScheme.primary,
            modifier = Modifier.size(MaaDesignTokens.IconSize.md),
        )
        Text(text = label, style = MaterialTheme.typography.bodyLarge)
    }
}

private const val MIME_ZIP = "application/zip"
