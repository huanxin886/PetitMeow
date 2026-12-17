package com.aliothmoon.maafw.remote.internal

import com.aliothmoon.maafw.constant.AndroidVersions
import com.aliothmoon.maafw.third.Ln
import com.aliothmoon.maafw.third.wrappers.WindowManager
import java.lang.reflect.InvocationTargetException
import java.util.concurrent.atomic.AtomicBoolean

/**
 * 虚拟屏动态 IME 策略控制器（Mode 2: `DISPLAY_IME_POLICY_FALLBACK_DISPLAY`）：
 * - 人工预览可见且无自动化任务运行时（`previewAttached && !previewPipOrHidden && !automationRunning`），
 *   将活跃后台虚拟屏的 IME 策略切为 `DISPLAY_IME_POLICY_FALLBACK_DISPLAY (1)`，
 *   让用户在虚拟屏内点击输入框时，原生输入法直接弹在物理主屏（Display #0）并将文字提交到虚拟屏；
 * - 自动化起跑、退出预览、进入 PiP/隐藏或虚拟屏重建时，切回 `DISPLAY_IME_POLICY_HIDE (2)`，
 *   避免软键盘遮挡自动化识别或在后台误弹出；
 * - 延续 VD-02 兼容原则：API < 31、非受信任虚拟屏（缺 TRUSTED）或 ROM 抛 SecurityException 时，
 *   单次显式警告并优雅跳过，绝不抛异常阻断预览或自动化流程。
 */
internal class VirtualDisplayImePolicyController(
    private val warnedOnce: AtomicBoolean = AtomicBoolean(false),
    private val logInfo: (String) -> Unit = { Ln.i(it) },
    private val logWarn: (String) -> Unit = { Ln.w(it) },
) {
    private val lock = Any()
    private var lastDisplayId: Int = VirtualDisplayManager.DISPLAY_NONE
    private var lastGeneration: Long = 0L
    private var lastAppliedPolicy: Int = POLICY_NONE

    /** 记录初始建屏时已下发的策略，避免同代次同策略重复触发 Binder IPC */
    fun recordInitialPolicy(displayId: Int, generation: Long, policy: Int) {
        if (displayId <= 0 || generation <= 0L) return
        synchronized(lock) {
            lastDisplayId = displayId
            lastGeneration = generation
            lastAppliedPolicy = policy
        }
    }

    /** 虚拟屏销毁或停机时清空缓存，确保后续重建（即使复用同 displayId）一定会重新下发策略 */
    fun reset() {
        synchronized(lock) {
            lastDisplayId = VirtualDisplayManager.DISPLAY_NONE
            lastGeneration = 0L
            lastAppliedPolicy = POLICY_NONE
        }
    }

    internal data class ImePolicySnapshot(
        val displayId: Int,
        val generation: Long,
        val requestedFlags: Int,
        val effectiveDisplayFlags: Int?,
        val previewAttached: Boolean,
        val previewPipOrHidden: Boolean,
        val automationRunning: Boolean,
    )

    /** 在锁内原子读取最新状态并同步活跃虚拟屏的 IME 策略，避免跨 Binder 线程旧快照覆盖新状态 */
    fun sync(
        sdkInt: Int,
        readSnapshot: () -> ImePolicySnapshot,
        invokeSetPolicy: (displayId: Int, policy: Int) -> Unit,
    ): VirtualDisplayManager.ImePolicyResult {
        synchronized(lock) {
            val snapshot = readSnapshot()
            if (snapshot.displayId <= 0 || snapshot.generation <= 0L) {
                return VirtualDisplayManager.ImePolicyResult(
                    applied = false,
                    skipped = true,
                    warningCode = null,
                    detail = "no_active_virtual_display",
                )
            }
            val desiredPolicy = resolveDesiredPolicy(
                previewAttached = snapshot.previewAttached,
                previewPipOrHidden = snapshot.previewPipOrHidden,
                automationRunning = snapshot.automationRunning,
            )
            if (lastDisplayId == snapshot.displayId &&
                lastGeneration == snapshot.generation &&
                lastAppliedPolicy == desiredPolicy
            ) {
                return VirtualDisplayManager.ImePolicyResult(
                    applied = false,
                    skipped = true,
                    warningCode = null,
                    detail = "unchanged_${policyName(desiredPolicy)}",
                )
            }
            val result = applyDisplayImePolicy(
                sdkInt = sdkInt,
                displayId = snapshot.displayId,
                policy = desiredPolicy,
                requestedFlags = snapshot.requestedFlags,
                effectiveDisplayFlags = snapshot.effectiveDisplayFlags,
                warnedOnce = warnedOnce,
                logWarn = logWarn,
                invokeSetPolicy = { invokeSetPolicy(snapshot.displayId, desiredPolicy) },
            )
            if (result.applied) {
                lastDisplayId = snapshot.displayId
                lastGeneration = snapshot.generation
                lastAppliedPolicy = desiredPolicy
                logInfo(
                    "VD IME policy switched: displayId=${snapshot.displayId} gen=${snapshot.generation}" +
                        " policy=${policyName(desiredPolicy)}" +
                        " (preview=${snapshot.previewAttached} pipOrHidden=${snapshot.previewPipOrHidden}" +
                        " automation=${snapshot.automationRunning})",
                )
            }
            return result
        }
    }

    /** 根据当前预览/PiP/自动化状态同步活跃虚拟屏的 IME 策略 */
    fun sync(
        sdkInt: Int,
        displayId: Int,
        generation: Long,
        requestedFlags: Int,
        effectiveDisplayFlags: Int?,
        previewAttached: Boolean,
        previewPipOrHidden: Boolean,
        automationRunning: Boolean,
        invokeSetPolicy: (displayId: Int, policy: Int) -> Unit,
    ): VirtualDisplayManager.ImePolicyResult = sync(
        sdkInt = sdkInt,
        readSnapshot = {
            ImePolicySnapshot(
                displayId = displayId,
                generation = generation,
                requestedFlags = requestedFlags,
                effectiveDisplayFlags = effectiveDisplayFlags,
                previewAttached = previewAttached,
                previewPipOrHidden = previewPipOrHidden,
                automationRunning = automationRunning,
            )
        },
        invokeSetPolicy = invokeSetPolicy,
    )

    companion object {
        private const val POLICY_NONE = -1

        internal fun resolveDesiredPolicy(
            previewAttached: Boolean,
            previewPipOrHidden: Boolean,
            automationRunning: Boolean,
        ): Int = if (previewAttached && !previewPipOrHidden && !automationRunning) {
            WindowManager.DISPLAY_IME_POLICY_FALLBACK_DISPLAY
        } else {
            WindowManager.DISPLAY_IME_POLICY_HIDE
        }

        internal fun policyName(policy: Int): String = when (policy) {
            WindowManager.DISPLAY_IME_POLICY_LOCAL -> "LOCAL"
            WindowManager.DISPLAY_IME_POLICY_FALLBACK_DISPLAY -> "FALLBACK_DISPLAY"
            WindowManager.DISPLAY_IME_POLICY_HIDE -> "HIDE"
            else -> "UNKNOWN($policy)"
        }

        internal fun applyDisplayImePolicy(
            sdkInt: Int,
            displayId: Int,
            policy: Int,
            requestedFlags: Int,
            effectiveDisplayFlags: Int?,
            warnedOnce: AtomicBoolean,
            logWarn: (String) -> Unit = { Ln.w(it) },
            invokeSetPolicy: () -> Unit,
        ): VirtualDisplayManager.ImePolicyResult {
            if (sdkInt < AndroidVersions.API_31_ANDROID_12) {
                return VirtualDisplayManager.ImePolicyResult(
                    applied = false,
                    skipped = true,
                    warningCode = null,
                    detail = "api_below_31",
                )
            }
            val trustedRequested = (requestedFlags and VirtualDisplayManager.VIRTUAL_DISPLAY_FLAG_TRUSTED) != 0
            val trustedEffective = effectiveDisplayFlags == null ||
                (effectiveDisplayFlags and VirtualDisplayManager.DISPLAY_FLAG_TRUSTED) != 0
            val name = policyName(policy)
            if (!trustedRequested || !trustedEffective) {
                if (warnedOnce.compareAndSet(false, true)) {
                    logWarn(
                        "VD-02 [${VirtualDisplayManager.IME_WARNING_UNTRUSTED_SKIPPED}]: display $displayId is untrusted " +
                            "(sdk=$sdkInt, reqTrusted=$trustedRequested, effTrusted=$trustedEffective), " +
                            "skipping setDisplayImePolicy($name); non-fatal and unrelated to white-screen rendering",
                    )
                }
                return VirtualDisplayManager.ImePolicyResult(
                    applied = false,
                    skipped = true,
                    warningCode = VirtualDisplayManager.IME_WARNING_UNTRUSTED_SKIPPED,
                    detail = "untrusted_display_skipped",
                )
            }
            return try {
                invokeSetPolicy()
                VirtualDisplayManager.ImePolicyResult(
                    applied = true,
                    skipped = false,
                    warningCode = null,
                    detail = "applied_$name",
                )
            } catch (t: Throwable) {
                val root = if (t is InvocationTargetException && t.targetException != null) t.targetException else t
                val isSecurity = root is SecurityException
                val code = if (isSecurity) VirtualDisplayManager.IME_WARNING_UNTRUSTED_SKIPPED else null
                if (!isSecurity || warnedOnce.compareAndSet(false, true)) {
                    logWarn(
                        "VD-02 [${code ?: "IME_POLICY_FAILED"}]: setDisplayImePolicy($name) on display $displayId " +
                            "downgraded: ${root.message}",
                    )
                }
                VirtualDisplayManager.ImePolicyResult(
                    applied = false,
                    skipped = false,
                    warningCode = code,
                    detail = root.message ?: root.javaClass.simpleName,
                )
            }
        }
    }
}
