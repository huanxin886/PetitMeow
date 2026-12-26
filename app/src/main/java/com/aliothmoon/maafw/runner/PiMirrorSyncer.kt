package com.aliothmoon.maafw.runner

import android.os.ParcelFileDescriptor
import android.os.RemoteException
import com.aliothmoon.maafw.RemoteService
import com.aliothmoon.maafw.domain.RemoteBackend
import com.aliothmoon.maafw.domain.RunMode
import com.aliothmoon.maafw.remote.internal.PiMirror
import timber.log.Timber
import java.io.File
import java.util.concurrent.atomic.AtomicReference

/** 受控 PI 镜像同步结果（仅在 `REMOTE_ONLY_PI_UNAVAILABLE` 时触发） */
sealed interface PiMirrorSyncResult {
    data class Success(
        val effectivePiRoot: File,
        val reused: Boolean,
        val fingerprint: String,
    ) : PiMirrorSyncResult

    data class Failed(
        val reason: String,
        val error: Throwable? = null,
    ) : PiMirrorSyncResult
}

/** 可注入的镜像同步策略：生产走 Binder 管道流式同步，单测可无静态 mock 直接替身 */
fun interface PiMirrorSyncer {
    fun sync(piRoot: File, service: RemoteService): PiMirrorSyncResult
}

/**
 * 生产端受控镜像同步器：
 * 1. 计算本地 [piRoot] 确定性指纹，先询远端 `getStagedPiRootIfMatches(110)`，一致时 0 拷贝直接复用；
 * 2. 未命中时经 `ParcelFileDescriptor.createPipe()` 后台线程无压缩流式写入，主调线程同步调用 `stagePiFromPipe(111)`；
 * 3. 对旧版未升级特权进程的 `AbstractMethodError` / `NoSuchMethodError` / `SecurityException` / `RemoteException`
 *    安全降级返回 [PiMirrorSyncResult.Failed]，绝不崩溃。
 */
object BinderPiMirrorSyncer : PiMirrorSyncer {

    private const val WRITER_JOIN_TIMEOUT_MS = 3_000L
    private const val WRITER_INTERRUPT_JOIN_MS = 1_000L

    override fun sync(piRoot: File, service: RemoteService): PiMirrorSyncResult {
        val fingerprint = try {
            PiMirror.computeFingerprint(piRoot)
        } catch (t: Throwable) {
            Timber.w(t, "Compute PI mirror fingerprint failed")
            return PiMirrorSyncResult.Failed("fingerprint_failed", t)
        }

        val matchedPath = try {
            service.getStagedPiRootIfMatches(fingerprint).orEmpty()
        } catch (e: AbstractMethodError) {
            Timber.w(e, "Legacy remote service lacks getStagedPiRootIfMatches")
            return PiMirrorSyncResult.Failed("legacy_remote_unsupported", e)
        } catch (e: NoSuchMethodError) {
            Timber.w(e, "Legacy remote service lacks getStagedPiRootIfMatches")
            return PiMirrorSyncResult.Failed("legacy_remote_unsupported", e)
        } catch (e: SecurityException) {
            Timber.w(e, "getStagedPiRootIfMatches denied")
            return PiMirrorSyncResult.Failed("remote_security_denied", e)
        } catch (e: RemoteException) {
            Timber.w(e, "getStagedPiRootIfMatches remote error")
            return PiMirrorSyncResult.Failed("remote_exception", e)
        }

        if (matchedPath.isNotBlank()) {
            return PiMirrorSyncResult.Success(
                effectivePiRoot = File(matchedPath),
                reused = true,
                fingerprint = fingerprint,
            )
        }

        val pipe = try {
            ParcelFileDescriptor.createPipe()
        } catch (t: Throwable) {
            Timber.w(t, "Create Binder pipe for PI mirror failed")
            return PiMirrorSyncResult.Failed("create_pipe_failed", t)
        }
        val readSide = pipe[0]
        val writeSide = pipe[1]
        val writerError = AtomicReference<Throwable?>(null)
        val writerThread = Thread({
            try {
                ParcelFileDescriptor.AutoCloseOutputStream(writeSide).use { output ->
                    PiMirror.writeArchive(piRoot, output)
                }
            } catch (t: Throwable) {
                writerError.set(t)
            } finally {
                runCatching { writeSide.close() }
            }
        }, "pi-mirror-writer").apply {
            isDaemon = true
            start()
        }

        val stagedPath = try {
            service.stagePiFromPipe(readSide, fingerprint).orEmpty()
        } catch (e: AbstractMethodError) {
            Timber.w(e, "Legacy remote service lacks stagePiFromPipe")
            return PiMirrorSyncResult.Failed("legacy_remote_unsupported", e)
        } catch (e: NoSuchMethodError) {
            Timber.w(e, "Legacy remote service lacks stagePiFromPipe")
            return PiMirrorSyncResult.Failed("legacy_remote_unsupported", e)
        } catch (e: SecurityException) {
            Timber.w(e, "stagePiFromPipe denied")
            return PiMirrorSyncResult.Failed("remote_security_denied", e)
        } catch (e: RemoteException) {
            Timber.w(e, "stagePiFromPipe remote error")
            return PiMirrorSyncResult.Failed("remote_exception", e)
        } finally {
            // 先关本地读端：若远端已提前拒绝返回，可立刻向写端触发 EPIPE，杜绝管道写满死锁
            runCatching { readSide.close() }
            runCatching { writerThread.join(WRITER_JOIN_TIMEOUT_MS) }
            if (writerThread.isAlive) {
                writerThread.interrupt()
                runCatching { writeSide.close() }
                runCatching { writerThread.join(WRITER_INTERRUPT_JOIN_MS) }
            }
        }

        val writeFailure = writerError.get()
        if (writeFailure != null) {
            Timber.w(writeFailure, "PI mirror writer failed")
            return PiMirrorSyncResult.Failed("writer_failed", writeFailure)
        }
        if (stagedPath.isBlank()) {
            return PiMirrorSyncResult.Failed("remote_stage_rejected")
        }
        return PiMirrorSyncResult.Success(
            effectivePiRoot = File(stagedPath),
            reused = false,
            fingerprint = fingerprint,
        )
    }
}

/**
 * 解析发给特权端的资源包路径列表：
 * - 非镜像模式与原行为逐字一致；
 * - 镜像模式下所有相对路径与本地存在的 `overrides/` 覆写层均映射到 [effectivePiRoot] 下，
 *   绝不把特权端不可访问的外部 [localPiRoot] 路径带入 `resourcePaths`。
 */
internal fun resolveEffectiveResourcePaths(
    localPiRoot: File,
    effectivePiRoot: File,
    planBundlePaths: List<String>,
): List<String> {
    val mirrored = localPiRoot.absolutePath != effectivePiRoot.absolutePath
    val localCanon = if (mirrored) runCatching { localPiRoot.canonicalFile }.getOrDefault(localPiRoot.absoluteFile) else null
    val basePaths = planBundlePaths.map { raw ->
        val rawFile = File(raw)
        if (!rawFile.isAbsolute) {
            File(effectivePiRoot, raw).absolutePath
        } else if (mirrored && localCanon != null) {
            val rawCanon = runCatching { rawFile.canonicalFile }.getOrDefault(rawFile)
            val prefix = localCanon.path.trimEnd(File.separatorChar) + File.separatorChar
            if (rawCanon.path == localCanon.path) {
                effectivePiRoot.absolutePath
            } else if (rawCanon.path.startsWith(prefix)) {
                val rel = rawCanon.path.removePrefix(prefix)
                File(effectivePiRoot, rel).absolutePath
            } else {
                raw
            }
        } else {
            raw
        }
    }
    if (!mirrored) {
        return PetitAgentEnv.appendOverridesLayer(localPiRoot, basePaths)
    }
    // 镜像目录在 /data/local/tmp 下主应用侧不可读，因此按本地可读的 localPiRoot 探测叠加层并映射至 effectivePiRoot
    val localBase = runCatching { localPiRoot.canonicalFile }.getOrDefault(localPiRoot.absoluteFile)
    val has1080p = PetitAgentEnv.has1080pBundleLayer(basePaths)
    val localHotfixDirs = listOfNotNull(
        PetitAgentEnv.hotfixResourceDir(localPiRoot).takeIf { it.isDirectory },
        if (has1080p) PetitAgentEnv.hotfixResource1080pDir(localPiRoot).takeIf { it.isDirectory } else null,
        PetitAgentEnv.modelHotfixDir(localPiRoot).takeIf { PetitAgentEnv.hasEffectiveModelHotfixFiles(localPiRoot) },
    )
    val localOverridesDir = PetitAgentEnv.findEffectiveOverridesResourceDir(localPiRoot)
    if (localHotfixDirs.isEmpty() && localOverridesDir == null) return basePaths

    fun mapLocalToEffective(localDir: File): File? {
        val dirCanon = runCatching { localDir.canonicalFile }.getOrDefault(localDir.absoluteFile)
        val relPath = runCatching { dirCanon.relativeTo(localBase).path }.getOrNull()
            ?.takeIf { it.isNotBlank() && !it.startsWith("..") }
            ?: return null
        return File(effectivePiRoot, relPath)
    }

    val result = basePaths.toMutableList()
    val mappedOverrides = localOverridesDir?.let(::mapLocalToEffective)
    val overridesRoot = File(effectivePiRoot, PetitAgentEnv.OVERRIDES_DIR_NAME)
    val overridesNested = File(overridesRoot, "resource")
    // 先抽离 basePaths 中可能预存的 overrides 层，保证最终 6 层顺序严格自洽
    val extractedOverrides = mutableListOf<String>()
    val iter = result.iterator()
    while (iter.hasNext()) {
        val existing = iter.next()
        val isOverridesLayer = (mappedOverrides != null && PetitAgentEnv.sameDirectoryPath(existing, mappedOverrides)) ||
            PetitAgentEnv.sameDirectoryPath(existing, overridesRoot) ||
            PetitAgentEnv.sameDirectoryPath(existing, overridesNested)
        if (isOverridesLayer) {
            extractedOverrides += existing
            iter.remove()
        }
    }

    for (localDir in localHotfixDirs) {
        val mappedDir = mapLocalToEffective(localDir) ?: continue
        if (result.none { PetitAgentEnv.sameDirectoryPath(it, mappedDir) }) {
            result += mappedDir.absolutePath
        }
    }

    for (overridePath in extractedOverrides) {
        if (result.none { PetitAgentEnv.sameDirectoryPath(it, File(overridePath)) }) {
            result += overridePath
        }
    }
    if (mappedOverrides != null && result.none { PetitAgentEnv.sameDirectoryPath(it, mappedOverrides) }) {
        result += mappedOverrides.absolutePath
    }
    return result
}

/**
 * 构造发给 agent 的环境变量映射：
 * - 非镜像模式与原逻辑一致（保留 plan.piEnv 中显式值，缺省补 PI_USER_DATA_DIR）；
 * - 镜像模式强制将 `PI_USER_DATA_DIR` 与 `PETIT_OVERRIDES_DIR` 对齐至 [effectivePiRoot]，
 *   防止 plan.piEnv 预填的主应用外部目录引发 agent EACCES。
 */
internal fun resolveEffectivePiEnv(
    plan: RunPlan,
    backend: RemoteBackend,
    runMode: RunMode,
    localPiRoot: File,
    effectivePiRoot: File,
    foregroundSafeInsets: PetitAgentEnv.SafeInsets,
    inferenceThreads: Int? = null,
    inferenceEp: InferenceEp? = null,
    aiCpuAffinity: Boolean? = null,
    aiNcnnFp16: Boolean? = null,
    experimentalMobileModels: Boolean? = null,
    modelPrecisions: Map<String, String> = emptyMap(),
    displayDpi: Int = 0,
    displayShortSide: Int? = null,
    accountSaltFile: String? = null,
    multiAccountStatsEnabled: Boolean? = null,
    fishDetLut: FishDetLutConfig? = null,
    debugMode: Boolean? = null,
    traceId: String? = plan.traceId,
    spanId: String? = plan.spanId,
    runId: String? = null,
    visionTelemetryCaptureEnabled: Boolean = false,
): Map<String, String> {
    if (plan.agents.isEmpty()) return plan.piEnv
    val mirrored = localPiRoot.absolutePath != effectivePiRoot.absolutePath
    val petitEnv = PetitAgentEnv.build(
        backend = backend,
        runMode = runMode,
        piRoot = effectivePiRoot,
        foregroundSafeInsets = foregroundSafeInsets,
        inferenceThreads = inferenceThreads,
        inferenceEp = inferenceEp,
        aiCpuAffinity = aiCpuAffinity,
        aiNcnnFp16 = aiNcnnFp16,
        experimentalMobileModels = experimentalMobileModels,
        modelPrecisions = modelPrecisions,
        displayDpi = displayDpi,
        displayShortSide = displayShortSide,
        accountSaltFile = accountSaltFile,
        multiAccountStatsEnabled = multiAccountStatsEnabled,
        fishDetLut = fishDetLut,
        debugMode = debugMode,
        traceId = traceId,
        spanId = spanId,
        runId = runId,
        visionTelemetryCaptureEnabled = visionTelemetryCaptureEnabled,
        probePiRoot = localPiRoot,
    )
    return buildMap {
        put(PiAgentEnv.USER_DATA_DIR_KEY, effectivePiRoot.absolutePath)
        putAll(plan.piEnv)
        if (mirrored) {
            put(PiAgentEnv.USER_DATA_DIR_KEY, effectivePiRoot.absolutePath)
        }
        putAll(petitEnv)
    }
}
