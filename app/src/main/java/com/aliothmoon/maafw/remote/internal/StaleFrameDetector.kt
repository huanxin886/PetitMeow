package com.aliothmoon.maafw.remote.internal

import com.aliothmoon.maafw.constant.AndroidVersions
import com.aliothmoon.maafw.runner.DisplayErrorCodes

/**
 * 帧停了以后，要连续几次确认画面的主人不在了才算残影；纯逻辑，便于单测
 */
class StaleFrameDetector {

    /** 判不出也算 [STILL_THERE] */
    enum class Observation { GONE, STILL_THERE }

    private var lastCount = -1L
    private var goneStreak = 0

    /**
     * 每拍调一次，返回 true 表示该换黑帧了。帧计数变了就不调 [observe]——比的是「不等」而不是「变大」，
     * 虚拟屏重建会把计数清零，那也是有新画面要来。[observe] 返回 null 表示这一拍没查，不算数也不清零
     */
    fun onTick(frameCount: Long, observe: () -> Observation?): Boolean {
        if (frameCount != lastCount) {
            lastCount = frameCount
            goneStreak = 0
            return false
        }
        val observation = observe() ?: return false
        goneStreak = if (observation == Observation.GONE) minOf(goneStreak + 1, CONFIRMATIONS) else 0
        return goneStreak >= CONFIRMATIONS
    }

    private companion object {
        const val CONFIRMATIONS = 2
    }
}

/** 原生层 `FillFrameHealthMetrics12` 返回的 12 元组结构化视图 */
data class NativeFrameHealthMetrics(
    val producedFrameSeq: Long,
    val lastNewFrameMonotonicMs: Long,
    /** 无真实生产帧或仅黑帧种子时为 null（对应原生哨兵 -1L，绝不写 0 伪装新帧） */
    val frameAgeMs: Long?,
    val bufferReadCount: Long,
    val displayGeneration: Long,
    val width: Int,
    val height: Int,
    val lumaMin: Int,
    val lumaMax: Int,
    val lumaMean: Int,
    val isSolidWhite: Boolean,
    val isSolidBlack: Boolean,
    val isBlankSeeded: Boolean,
    val contentHash: Long,
) {
    val solidStateWire: String
        get() = when {
            isBlankSeeded -> "blank_seeded"
            isSolidWhite -> "solid_white"
            isSolidBlack -> "solid_black"
            else -> "normal"
        }

    companion object {
        const val METRICS_LENGTH = 12
        private const val FLAG_SOLID_WHITE = 1L shl 0
        private const val FLAG_SOLID_BLACK = 1L shl 1
        private const val FLAG_BLANK_SEEDED = 1L shl 2

        fun fromRawArray(raw: LongArray?): NativeFrameHealthMetrics {
            if (raw == null || raw.size < METRICS_LENGTH) {
                return NativeFrameHealthMetrics(
                    producedFrameSeq = 0L,
                    lastNewFrameMonotonicMs = 0L,
                    frameAgeMs = null,
                    bufferReadCount = 0L,
                    displayGeneration = 0L,
                    width = 0,
                    height = 0,
                    lumaMin = 0,
                    lumaMax = 0,
                    lumaMean = 0,
                    isSolidWhite = false,
                    isSolidBlack = false,
                    isBlankSeeded = true,
                    contentHash = 0L,
                )
            }
            val flags = raw[10]
            return NativeFrameHealthMetrics(
                producedFrameSeq = raw[0],
                lastNewFrameMonotonicMs = raw[1],
                frameAgeMs = raw[2].takeIf { it >= 0L },
                bufferReadCount = raw[3],
                displayGeneration = raw[4],
                width = raw[5].toInt(),
                height = raw[6].toInt(),
                lumaMin = raw[7].toInt().coerceIn(0, 255),
                lumaMax = raw[8].toInt().coerceIn(0, 255),
                lumaMean = raw[9].toInt().coerceIn(0, 255),
                isSolidWhite = (flags and FLAG_SOLID_WHITE) != 0L,
                isSolidBlack = (flags and FLAG_SOLID_BLACK) != 0L,
                isBlankSeeded = (flags and FLAG_BLANK_SEEDED) != 0L,
                contentHash = raw[11],
            )
        }
    }
}

/** VD-01 帧健康分诊状态：严格区分旧缓存、持续白帧、单张白屏宽限、正常静态加载页与错屏 */
enum class FrameHealthStatus {
    OK,
    LOADING_STATIC,
    SINGLE_SOLID_TOLERATED,
    CAPTURE_STALE,
    FRAME_WHITE_PERSISTENT,
    DISPLAY_TARGET_MISMATCH,
}

/** 分诊建议的受控处置动作（首版受控恢复上限 1 次，超限直接停止诊断，严禁循环杀进程） */
enum class RecoveryAction {
    NONE,
    CONTROLLED_RECOVER,
    STOP_AND_DIAGNOSE,
}

data class FrameHealthPolicy(
    /** 原生生产帧号不变且帧龄超过该值，判 CAPTURE_STALE */
    val staleFrameTimeoutMs: Long = 8_000L,
    /** 建屏后始终无任何真实生产帧的首帧超时 */
    val noFirstFrameTimeoutMs: Long = 15_000L,
    /** 连续递增的新帧均为纯白的最小帧数阈值（单张开屏白帧不误杀） */
    val solidWhiteMinFrames: Int = 3,
    /** 连续纯白新帧持续时长阈值（稳态运行期） */
    val solidWhitePersistMs: Long = 5_000L,
    /** 冷启动开屏阶段连续纯白/纯黑新帧持续时长阈值（避免 5s 误杀 Unity 开屏白屏，超长异常仍熔断） */
    val coldStartSolidWhitePersistMs: Long = 28_000L,
    /** 新帧非纯色且内容摘要长期近似时归类 LOADING_STATIC */
    val staticLoadingThresholdMs: Long = 8_000L,
    /** 首版受控恢复预算上限（最多 1 次） */
    val maxRecoveryAttempts: Int = 1,
    /** 冷启动开屏二段切窗漂移允许的受控拉回次数（稳态遵循 maxRecoveryAttempts，期间仍严格禁触控） */
    val maxColdStartDriftRecoveries: Int = 2,
    /** 冷启动开屏阶段原生生产帧号停滞宽限阈值（覆盖 API 30 等设备游戏开屏静态过场，防 8s 即早熔断） */
    val coldStartStaleFrameTimeoutMs: Long = 28_000L,
) {
    companion object {
        /** API 29 云手机冷启动与首帧渲染更慢，放宽首帧超时至 30s 防误杀正常输入。 */
        const val LEGACY_API29_NO_FIRST_FRAME_TIMEOUT_MS = 30_000L

        fun forSdk(sdkInt: Int): FrameHealthPolicy =
            if (sdkInt <= AndroidVersions.API_29_ANDROID_10) {
                FrameHealthPolicy(noFirstFrameTimeoutMs = LEGACY_API29_NO_FIRST_FRAME_TIMEOUT_MS)
            } else {
                FrameHealthPolicy()
            }
    }
}

data class FrameHealthSample(
    val nowElapsedMs: Long,
    val displayModeBackground: Boolean,
    val displayId: Int,
    val expectedDisplayGeneration: Long,
    val observedDisplayGeneration: Long,
    val targetOnExpectedDisplay: Boolean?,
    val targetObservedDisplayId: Int?,
    val producedFrameSeq: Long,
    val lastNewFrameElapsedMs: Long,
    val bufferReadCount: Long,
    val isSolidWhite: Boolean,
    val isSolidBlack: Boolean,
    val isBlankSeeded: Boolean,
    val lumaMin: Int,
    val lumaMax: Int,
    val lumaMean: Int,
    val contentHash: Long,
    val targetProcessAlive: Boolean?,
    /** 是否处于冷启动开屏宽限窗口（PetitStartApp/PetitStartGame 执行期或 start_app 后前 30s） */
    val inColdStartWindow: Boolean = false,
)

data class FrameHealthVerdict(
    val status: FrameHealthStatus,
    val errorCode: String?,
    val allowBusinessInput: Boolean,
    val recoveryAction: RecoveryAction,
    val recoveryAttempts: Int,
    val recoveryBudget: Int,
    val producedFrameSeq: Long,
    val frameAgeMs: Long?,
    val bufferReadCount: Long,
    val detail: String,
)

/**
 * VD-01 纯逻辑帧健康分诊器：
 * 1. 先核查目标屏归属与 displayGeneration，错屏/主屏 0/过期代次立即拦截后台触控；
 * 2. 再核查原生生产帧号是否推进，绝不把「重复读缓存 203 次」当作 203 张新帧，也不在无新帧时误判持续白帧；
 * 3. 仅在原生生产帧号持续递增且连续纯白超阈值时判 FRAME_WHITE_PERSISTENT，容忍单张开屏白帧；
 * 4. 非纯色静态加载页归类 LOADING_STATIC，绝不仅凭静态像素断言进程死亡；
 * 5. 受控恢复严格受 [FrameHealthPolicy.maxRecoveryAttempts] 约束，超限即 STOP_AND_DIAGNOSE。
 */
class FrameHealthTriage(
    private val policy: FrameHealthPolicy = FrameHealthPolicy(),
) {
    private var trackedGeneration: Long = -1L
    private var firstObservedMs: Long = -1L
    private var lastProducedSeq: Long = -1L
    private var solidWhiteNewFrames: Int = 0
    private var solidWhiteSinceMs: Long? = null
    private var solidBlackNewFrames: Int = 0
    private var solidBlackSinceMs: Long? = null
    private var lastContentHash: Long? = null
    private var sameHashSinceMs: Long? = null
    private var recoveryAttempts: Int = 0
    private var driftRecoveryAttempts: Int = 0
    private var escalatedCurrentGen: Boolean = false

    fun currentRecoveryAttempts(): Int = recoveryAttempts

    fun evaluate(sample: FrameHealthSample): FrameHealthVerdict {
        val computedAgeMs = if (sample.producedFrameSeq > 0L && sample.lastNewFrameElapsedMs > 0L && !sample.isBlankSeeded) {
            (sample.nowElapsedMs - sample.lastNewFrameElapsedMs).coerceAtLeast(0L)
        } else {
            null
        }

        // 1. 后台模式先校验有效非零屏号、代次一致与目标归属
        if (sample.displayModeBackground) {
            if (sample.displayId <= 0) {
                return verdict(
                    status = FrameHealthStatus.DISPLAY_TARGET_MISMATCH,
                    errorCode = DisplayErrorCodes.DISPLAY_TARGET_MISMATCH,
                    allowInput = false,
                    action = RecoveryAction.STOP_AND_DIAGNOSE,
                    sample = sample,
                    ageMs = computedAgeMs,
                    detail = "background displayId invalid: ${sample.displayId}",
                )
            }
            if (sample.expectedDisplayGeneration <= 0L ||
                sample.observedDisplayGeneration != sample.expectedDisplayGeneration
            ) {
                return verdict(
                    status = FrameHealthStatus.DISPLAY_TARGET_MISMATCH,
                    errorCode = DisplayErrorCodes.DISPLAY_GENERATION_STALE,
                    allowInput = false,
                    action = RecoveryAction.STOP_AND_DIAGNOSE,
                    sample = sample,
                    ageMs = computedAgeMs,
                    detail = "displayGeneration mismatch: expected=${sample.expectedDisplayGeneration} observed=${sample.observedDisplayGeneration}",
                )
            }
            if (sample.targetObservedDisplayId == 0 || sample.targetOnExpectedDisplay == false) {
                return verdict(
                    status = FrameHealthStatus.DISPLAY_TARGET_MISMATCH,
                    errorCode = DisplayErrorCodes.DISPLAY_TARGET_MISMATCH,
                    allowInput = false,
                    action = allocateDriftRecovery(sample.inColdStartWindow),
                    sample = sample,
                    ageMs = computedAgeMs,
                    detail = "target not on expected display ${sample.displayId} (observed=${sample.targetObservedDisplayId}, coldStart=${sample.inColdStartWindow})",
                )
            }
        }

        // 新代次（例如完成受控重建后）重置本代次帧追踪状态，但保留整轮已消耗的 recoveryAttempts
        if (sample.observedDisplayGeneration != trackedGeneration) {
            trackedGeneration = sample.observedDisplayGeneration
            firstObservedMs = sample.nowElapsedMs
            lastProducedSeq = -1L
            solidWhiteNewFrames = 0
            solidWhiteSinceMs = null
            solidBlackNewFrames = 0
            solidBlackSinceMs = null
            lastContentHash = null
            sameHashSinceMs = null
            escalatedCurrentGen = false
        }
        if (firstObservedMs < 0L) {
            firstObservedMs = sample.nowElapsedMs
        }

        // 2. 尚未出现任何真实生产帧
        if (sample.producedFrameSeq <= 0L || sample.isBlankSeeded) {
            val waited = (sample.nowElapsedMs - firstObservedMs).coerceAtLeast(0L)
            return if (waited >= policy.noFirstFrameTimeoutMs) {
                verdict(
                    status = FrameHealthStatus.CAPTURE_STALE,
                    errorCode = DisplayErrorCodes.CAPTURE_STALE,
                    allowInput = false,
                    action = allocateRecovery(),
                    sample = sample,
                    ageMs = null,
                    detail = "no real producer frame for ${waited}ms (reads=${sample.bufferReadCount})",
                )
            } else {
                verdict(
                    status = FrameHealthStatus.SINGLE_SOLID_TOLERATED,
                    errorCode = null,
                    allowInput = false,
                    action = RecoveryAction.NONE,
                    sample = sample,
                    ageMs = null,
                    detail = "awaiting first producer frame (${waited}ms)",
                )
            }
        }

        val isNewFrame = sample.producedFrameSeq != lastProducedSeq
        lastProducedSeq = sample.producedFrameSeq

        // 3. 生产帧号未推进且帧龄超限 -> CAPTURE_STALE（优先于纯白判定，防止把旧缓存白图误判为持续白帧）
        // 冷启动开屏阶段游戏可能静帧停留在开屏白底/加载页而不持续提交新帧，使用独立冷启动宽限阈值防 8s 早熔断
        val effectiveStaleTimeoutMs = if (sample.inColdStartWindow) {
            maxOf(policy.staleFrameTimeoutMs, policy.coldStartStaleFrameTimeoutMs)
        } else {
            policy.staleFrameTimeoutMs
        }
        if (!isNewFrame && computedAgeMs != null && computedAgeMs >= effectiveStaleTimeoutMs) {
            return verdict(
                status = FrameHealthStatus.CAPTURE_STALE,
                errorCode = DisplayErrorCodes.CAPTURE_STALE,
                allowInput = false,
                action = allocateRecovery(),
                sample = sample,
                ageMs = computedAgeMs,
                detail = "producedFrameSeq=${sample.producedFrameSeq} stalled for ${computedAgeMs}ms " +
                    "(threshold=${effectiveStaleTimeoutMs}ms, coldStart=${sample.inColdStartWindow}, reads=${sample.bufferReadCount})",
            )
        }

        // 4. 仅在原生生产帧号递增时累计纯白/纯黑新帧；冷启动开屏阶段使用独立宽限阈值防 5s 误杀 Unity 开屏白屏
        val effectiveSolidPersistMs = if (sample.inColdStartWindow) {
            maxOf(policy.solidWhitePersistMs, policy.coldStartSolidWhitePersistMs)
        } else {
            policy.solidWhitePersistMs
        }
        if (sample.isSolidWhite) {
            solidBlackNewFrames = 0
            solidBlackSinceMs = null
            if (isNewFrame) {
                if (solidWhiteNewFrames == 0) {
                    solidWhiteSinceMs = sample.nowElapsedMs
                }
                solidWhiteNewFrames += 1
            }
            val whiteDurationMs = solidWhiteSinceMs?.let { (sample.nowElapsedMs - it).coerceAtLeast(0L) } ?: 0L
            return if (solidWhiteNewFrames >= policy.solidWhiteMinFrames && whiteDurationMs >= effectiveSolidPersistMs) {
                verdict(
                    status = FrameHealthStatus.FRAME_WHITE_PERSISTENT,
                    errorCode = DisplayErrorCodes.FRAME_WHITE_PERSISTENT,
                    allowInput = false,
                    action = allocateRecovery(),
                    sample = sample,
                    ageMs = computedAgeMs,
                    detail = "persistent solid white: newWhiteFrames=$solidWhiteNewFrames duration=${whiteDurationMs}ms threshold=${effectiveSolidPersistMs}ms coldStart=${sample.inColdStartWindow} seq=${sample.producedFrameSeq}",
                )
            } else {
                verdict(
                    status = FrameHealthStatus.SINGLE_SOLID_TOLERATED,
                    errorCode = null,
                    allowInput = false,
                    action = RecoveryAction.NONE,
                    sample = sample,
                    ageMs = computedAgeMs,
                    detail = "tolerating transient solid white: newWhiteFrames=$solidWhiteNewFrames duration=${whiteDurationMs}ms threshold=${effectiveSolidPersistMs}ms coldStart=${sample.inColdStartWindow}",
                )
            }
        } else if (sample.isSolidBlack) {
            solidWhiteNewFrames = 0
            solidWhiteSinceMs = null
            if (isNewFrame) {
                if (solidBlackNewFrames == 0) {
                    solidBlackSinceMs = sample.nowElapsedMs
                }
                solidBlackNewFrames += 1
            }
            val blackDurationMs = solidBlackSinceMs?.let { (sample.nowElapsedMs - it).coerceAtLeast(0L) } ?: 0L
            return if (solidBlackNewFrames >= policy.solidWhiteMinFrames && blackDurationMs >= effectiveSolidPersistMs) {
                verdict(
                    status = FrameHealthStatus.CAPTURE_STALE,
                    errorCode = DisplayErrorCodes.CAPTURE_STALE,
                    allowInput = false,
                    action = allocateRecovery(),
                    sample = sample,
                    ageMs = computedAgeMs,
                    detail = "persistent solid black: newBlackFrames=$solidBlackNewFrames duration=${blackDurationMs}ms threshold=${effectiveSolidPersistMs}ms coldStart=${sample.inColdStartWindow} seq=${sample.producedFrameSeq}",
                )
            } else {
                verdict(
                    status = FrameHealthStatus.SINGLE_SOLID_TOLERATED,
                    errorCode = null,
                    allowInput = false,
                    action = RecoveryAction.NONE,
                    sample = sample,
                    ageMs = computedAgeMs,
                    detail = "tolerating transient solid black: newBlackFrames=$solidBlackNewFrames duration=${blackDurationMs}ms threshold=${effectiveSolidPersistMs}ms coldStart=${sample.inColdStartWindow}",
                )
            }
        } else {
            solidWhiteNewFrames = 0
            solidWhiteSinceMs = null
            solidBlackNewFrames = 0
            solidBlackSinceMs = null
        }

        // 5. 正常非纯色新帧：区分内容长期近似的静态加载页与活跃画面（不凭静态像素判死）
        if (lastContentHash == null || sample.contentHash != lastContentHash) {
            lastContentHash = sample.contentHash
            sameHashSinceMs = sample.nowElapsedMs
        }
        val staticDurationMs = sameHashSinceMs?.let { (sample.nowElapsedMs - it).coerceAtLeast(0L) } ?: 0L
        if (staticDurationMs >= policy.staticLoadingThresholdMs && sample.targetProcessAlive != false) {
            return verdict(
                status = FrameHealthStatus.LOADING_STATIC,
                errorCode = null,
                allowInput = true,
                action = RecoveryAction.NONE,
                sample = sample,
                ageMs = computedAgeMs,
                detail = "non-solid static content for ${staticDurationMs}ms (luma=${sample.lumaMin}..${sample.lumaMax})",
            )
        }

        return verdict(
            status = FrameHealthStatus.OK,
            errorCode = null,
            allowInput = true,
            action = RecoveryAction.NONE,
            sample = sample,
            ageMs = computedAgeMs,
            detail = "healthy producer frames seq=${sample.producedFrameSeq} age=${computedAgeMs}ms",
        )
    }

    private fun allocateRecovery(): RecoveryAction {
        if (!escalatedCurrentGen && recoveryAttempts < policy.maxRecoveryAttempts) {
            escalatedCurrentGen = true
            recoveryAttempts += 1
            return RecoveryAction.CONTROLLED_RECOVER
        }
        return RecoveryAction.STOP_AND_DIAGNOSE
    }

    /** 目标窗口漂移离屏时先尝试原地拉回（冷启动期放宽至 maxColdStartDriftRecoveries），超限再停机诊断 */
    private fun allocateDriftRecovery(inColdStartWindow: Boolean): RecoveryAction {
        val driftBudget = if (inColdStartWindow) {
            maxOf(policy.maxRecoveryAttempts, policy.maxColdStartDriftRecoveries)
        } else {
            policy.maxRecoveryAttempts
        }
        if (driftRecoveryAttempts < driftBudget) {
            driftRecoveryAttempts += 1
            recoveryAttempts += 1
            return RecoveryAction.CONTROLLED_RECOVER
        }
        return RecoveryAction.STOP_AND_DIAGNOSE
    }

    private fun verdict(
        status: FrameHealthStatus,
        errorCode: String?,
        allowInput: Boolean,
        action: RecoveryAction,
        sample: FrameHealthSample,
        ageMs: Long?,
        detail: String,
    ) = FrameHealthVerdict(
        status = status,
        errorCode = errorCode,
        allowBusinessInput = allowInput,
        recoveryAction = action,
        recoveryAttempts = recoveryAttempts,
        recoveryBudget = policy.maxRecoveryAttempts,
        producedFrameSeq = sample.producedFrameSeq,
        frameAgeMs = ageMs,
        bufferReadCount = sample.bufferReadCount,
        detail = detail,
    )
}
