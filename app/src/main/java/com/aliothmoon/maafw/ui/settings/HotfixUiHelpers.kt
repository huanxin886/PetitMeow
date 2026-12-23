package com.aliothmoon.maafw.ui.settings

import android.content.Context
import com.aliothmoon.maafw.R
import com.aliothmoon.maafw.i18n.UiText
import com.aliothmoon.maafw.i18n.resolve
import com.aliothmoon.maafw.project.HotfixRejectionCode
import com.aliothmoon.maafw.project.ModelHotfixRejectionCode
import com.aliothmoon.maafw.update.UpdateCheckFailure
import java.util.Locale
import java.util.concurrent.atomic.AtomicBoolean

/** 统一字节大小格式化（B / KB / MB / GB），供热更进度、模型体积与资源清理复用。 */
internal fun formatTransferBytes(bytes: Long): String {
    val safe = bytes.coerceAtLeast(0L)
    if (safe < 1024L) return "$safe B"
    val kb = safe / 1024.0
    if (kb < 1024.0) return String.format(Locale.US, "%.1f KB", kb)
    val mb = kb / 1024.0
    if (mb < 1024.0) return String.format(Locale.US, "%.1f MB", mb)
    return String.format(Locale.US, "%.2f GB", mb / 1024.0)
}

/** 格式化下载进度（已知总大小时输出 `done / total`，否则仅输出已下载量）。 */
internal fun formatTransferProgress(done: Long, total: Long): String =
    if (total > 0L) "${formatTransferBytes(done)} / ${formatTransferBytes(total)}" else formatTransferBytes(done)

/** 统一获取资源管理中心弹窗与两个热更子区共享的原子写锁，防止同帧双点或跨区并发写入。 */
internal fun tryAcquireWriteLock(writeEnabled: Boolean, writeLock: AtomicBoolean, onWorkingChange: (Boolean) -> Unit): Boolean {
    if (!writeEnabled || !writeLock.compareAndSet(false, true)) return false
    onWorkingChange(true)
    return true
}

/** 释放共享原子写锁并复位弹窗忙碌态。 */
internal fun releaseWriteLock(writeLock: AtomicBoolean, onWorkingChange: (Boolean) -> Unit) {
    onWorkingChange(false)
    writeLock.set(false)
}

/** 统一拼接热更新/模型检查失败原因与动态细节文案（位于 `ui/` 渲染层）。 */
internal fun formatHotfixCheckFailure(context: Context, reason: UiText, detail: UiText?): String {
    val base = reason.resolve(context)
    val detailText = detail?.resolve(context)?.takeIf(String::isNotBlank)
    return if (detailText != null) context.getString(R.string.update_fail_with_detail, base, detailText) else base
}

internal fun formatHotfixCheckFailure(context: Context, reason: UpdateCheckFailure, detail: UiText?): String =
    formatHotfixCheckFailure(context, reason.message, detail)

/** 将配置热更校验拒绝码映射为面向用户的提示文案（签名拒绝优先输出三语本地化文案）。 */
internal fun formatHotfixRejection(context: Context, code: HotfixRejectionCode, fallbackDetail: String): String = when (code) {
    HotfixRejectionCode.SIGNATURE_MISSING -> context.getString(R.string.hotfix_err_signature_missing)
    HotfixRejectionCode.SIGNATURE_INVALID -> context.getString(R.string.hotfix_err_signature_invalid)
    HotfixRejectionCode.EMPTY_ARCHIVE,
    HotfixRejectionCode.UNSAFE_ZIP_ENTRY,
    HotfixRejectionCode.FORBIDDEN_FILE_TYPE,
    HotfixRejectionCode.ARCHIVE_SHA256_MISSING,
    HotfixRejectionCode.ARCHIVE_SHA256_MISMATCH,
    HotfixRejectionCode.INVALID_MANIFEST,
    HotfixRejectionCode.FILE_MISSING_OR_HASH_MISMATCH,
    HotfixRejectionCode.AGENT_ABI_TOO_OLD,
    HotfixRejectionCode.UNSUPPORTED_CUSTOM_CAPABILITY,
    HotfixRejectionCode.INVALID_INTERFACE_JSON,
    HotfixRejectionCode.DISALLOWED_INTERFACE_URL,
    -> fallbackDetail.ifBlank { code.name }
}

/** 将模型热更校验拒绝码映射为面向用户的提示文案（签名拒绝优先输出三语本地化文案）。 */
internal fun formatModelHotfixRejection(context: Context, code: ModelHotfixRejectionCode, fallbackDetail: String): String = when (code) {
    ModelHotfixRejectionCode.SIGNATURE_MISSING -> context.getString(R.string.hotfix_err_signature_missing)
    ModelHotfixRejectionCode.SIGNATURE_INVALID -> context.getString(R.string.hotfix_err_signature_invalid)
    ModelHotfixRejectionCode.EMPTY_ARCHIVE,
    ModelHotfixRejectionCode.UNSAFE_ZIP_ENTRY,
    ModelHotfixRejectionCode.INVALID_RELATIVE_PATH,
    ModelHotfixRejectionCode.FORBIDDEN_FILE_TYPE,
    ModelHotfixRejectionCode.INVALID_ONNX_HEADER,
    ModelHotfixRejectionCode.INVALID_KEYS_FILE,
    ModelHotfixRejectionCode.SHA256_MISSING,
    ModelHotfixRejectionCode.SHA256_MISMATCH,
    ModelHotfixRejectionCode.AGENT_ABI_TOO_OLD,
    ModelHotfixRejectionCode.INVALID_MANIFEST,
    ModelHotfixRejectionCode.MODEL_FILE_MISSING,
    ModelHotfixRejectionCode.IO_ERROR,
    -> fallbackDetail.ifBlank { code.name }
}
