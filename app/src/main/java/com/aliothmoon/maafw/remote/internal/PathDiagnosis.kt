package com.aliothmoon.maafw.remote.internal

import android.system.ErrnoException
import android.system.Os
import android.system.OsConstants
import kotlinx.serialization.Serializable
import kotlinx.serialization.encodeToString
import kotlinx.serialization.json.Json
import java.io.File
import java.io.FileInputStream
import java.io.IOException
import java.nio.file.AccessDeniedException
import java.nio.file.Files
import java.nio.file.NoSuchFileException
import java.nio.file.NotDirectoryException
import java.util.concurrent.atomic.AtomicLong

/**
 * PI 资源目录与日志目录的脱敏结构化诊断（PI-01）。
 *
 * 设计原因：
 * 1. 黑鲨 KSR-A0 审计日志中特权进程 Binder 已连通但 setup() 全部返回 false，仅靠 File.isDirectory 丢失原始 errno，
 *    无法区分 EACCES/ENOENT/ENOTDIR 或 root 残留属主与存储挂载隔离。
 * 2. 必须严格区分「PI 根目录不可达」「入口文件 interface.json 不可读」「仅日志目录不可写」三类原因：
 *    仅日志目录不可写时只做降级标记，绝不能误报 PI 初始化失败。
 * 3. 输出面向跨进程回传与导出包，全程仅暴露脱敏角色与路径类别，不落盘原始 UID 或个人路径细节。
 */
internal object PathDiagnosis {

    const val ERROR_PI_ROOT_UNAVAILABLE = "PI_ROOT_UNAVAILABLE"
    const val ERROR_PI_ENTRY_UNREADABLE = "PI_ENTRY_UNREADABLE"
    const val ERROR_LOG_DIR_UNWRITABLE = "LOG_DIR_UNWRITABLE"

    const val DIVERGENCE_REMOTE_ONLY_PI_UNAVAILABLE = "REMOTE_ONLY_PI_UNAVAILABLE"

    const val UNKNOWN_LEGACY_REMOTE = "LEGACY_REMOTE_NO_DIAGNOSIS"
    const val UNKNOWN_MALFORMED_REMOTE = "MALFORMED_REMOTE_DIAGNOSIS"

    private const val ENTRY_FILE_NAME = "interface.json"
    private const val PI_DEBUG_DIR_NAME = "debug"

    private val setupAttemptSeq = AtomicLong(0L)
    private val longDigitsRegex = Regex("""\b\d{6,12}\b""")
    private val json = Json {
        ignoreUnknownKeys = true
        encodeDefaults = true
    }

    /** 脱敏后的进程身份，避免把原始数字 UID 暴露到导出日志 */
    @Serializable
    data class ProcessIdentity(
        val uidRole: String = "unknown",
        val gidRole: String = "unknown",
        val userSpace: String = "unknown",
        val processSide: String = "unknown",
    )

    @Serializable
    data class PathProbeResult(
        val targetRole: String,
        val pathCategory: String = "unknown",
        val targetExists: Boolean = false,
        val isDirectory: Boolean = false,
        val isRegularFile: Boolean = false,
        val isSymlink: Boolean = false,
        val statOk: Boolean = false,
        val errno: Int? = null,
        val errnoName: String? = null,
        val modeOctal: String? = null,
        val ownerRole: String = "unknown",
        val groupRole: String = "unknown",
        val readable: Boolean? = null,
        val writable: Boolean? = null,
        val accessErrno: Int? = null,
        val accessErrnoName: String? = null,
        val nearestVisibleAncestorCategory: String? = null,
        val nearestVisibleAncestorDepthUp: Int? = null,
        val nearestVisibleAncestorMode: String? = null,
        val nearestVisibleAncestorOwnerRole: String? = null,
        val mountFsType: String? = null,
        val mountPointCategory: String? = null,
    )

    @Serializable
    data class SetupDiagnosisReport(
        val schemaVersion: Int = 2,
        val setupAttemptSeq: Long? = null,
        val side: String = "remote",
        val outcome: String = "FAILED",
        val errorCode: String? = null,
        val piReady: Boolean = false,
        val entryReadable: Boolean = false,
        val logDirWritable: Boolean = false,
        val piDebugDirWritable: Boolean = false,
        val logDirDegraded: Boolean = false,
        val degradedReason: String? = null,
        val identity: ProcessIdentity = ProcessIdentity(),
        val piRootProbe: PathProbeResult = PathProbeResult(targetRole = "pi_root"),
        val entryProbe: PathProbeResult? = null,
        val logDirProbe: PathProbeResult? = null,
        val piDebugDirProbe: PathProbeResult? = null,
        val unknownReason: String? = null,
        val nextAction: String? = null,
    ) {
        fun toJson(): String = json.encodeToString(this)
    }

    @Serializable
    data class SetupDiagnosisComparison(
        val appSide: SetupDiagnosisReport,
        val remoteSide: SetupDiagnosisReport,
        val divergence: String,
        val effectiveErrorCode: String?,
        val effectiveOutcome: String,
    ) {
        /** 白名单小型证据字典，供 ServiceBootLogger 与 @logs 事件流直接消费 */
        fun summaryEvidence(): Map<String, String> = buildMap {
            put("divergence", divergence)
            put("appPiReady", appSide.piReady.toString())
            put("remotePiReady", remoteSide.piReady.toString())
            put("remoteEntryReadable", remoteSide.entryReadable.toString())
            put("remoteLogDirWritable", remoteSide.logDirWritable.toString())
            put("remoteLogDirDegraded", remoteSide.logDirDegraded.toString())
            put("appRole", appSide.identity.uidRole)
            put("remoteRole", remoteSide.identity.uidRole)
            put("remoteUserSpace", remoteSide.identity.userSpace)
            put("pathCategory", remoteSide.piRootProbe.pathCategory)
            remoteSide.setupAttemptSeq?.let { put("remoteSetupAttemptSeq", it.toString()) }
            remoteSide.piRootProbe.errnoName?.let { put("remotePiErrno", it) }
            remoteSide.entryProbe?.accessErrnoName?.let { put("remoteEntryErrno", it) }
            remoteSide.logDirProbe?.accessErrnoName?.let { put("remoteLogDirErrno", it) }
            remoteSide.piRootProbe.mountFsType?.let { put("remoteMountFs", it) }
            remoteSide.piRootProbe.ownerRole.takeIf { it != "unknown" }?.let { put("remoteOwnerRole", it) }
            remoteSide.unknownReason?.let { put("unknownReason", it) }
        }
    }

    internal sealed interface FsStatResult {
        data class Ok(
            val isDirectory: Boolean,
            val isRegularFile: Boolean,
            val isSymlink: Boolean,
            val modeOctal: String?,
            val ownerRole: String,
            val groupRole: String,
        ) : FsStatResult

        data class Error(
            val errno: Int?,
            val errnoName: String,
            val detail: String,
        ) : FsStatResult
    }

    internal sealed interface FsAccessResult {
        data object Allowed : FsAccessResult
        data class Denied(
            val errno: Int?,
            val errnoName: String,
            val detail: String,
        ) : FsAccessResult
    }

    internal interface FsProbe {
        fun processIdentity(side: String): ProcessIdentity
        fun readMountInfo(): List<String>
        fun stat(path: String): FsStatResult
        fun canListDir(path: String): FsAccessResult
        fun canReadFile(path: String): FsAccessResult
        fun ensureAndTestWritable(path: String): FsAccessResult
    }

    /**
     * 既有单行可读诊断入口，保留给旧调用方与 logcat 输出。
     * 补齐对目标路径的直接 stat errno 与脱敏角色，不再暴露原始数字 UID。
     */
    fun diagnose(path: File): String {
        val probe = DefaultFsProbe
        val mounts = probe.readMountInfo()
        val result = probePath(
            targetRole = "path",
            rawPath = path.absolutePath,
            mounts = mounts,
            probe = probe,
            checkDirListable = false,
            checkFileReadable = false,
            checkDirWritable = false,
        )
        val statSummary = if (result.statOk) {
            "owner=${result.ownerRole}:${result.groupRole} mode=${result.modeOctal ?: "?"}"
        } else {
            "errno=${result.errnoName ?: "UNKNOWN"}(${result.errno?.toString() ?: "?"})" +
                ", ancestor=${result.nearestVisibleAncestorCategory ?: "?"}" +
                "(up=${result.nearestVisibleAncestorDepthUp?.toString() ?: "?"}," +
                "owner=${result.nearestVisibleAncestorOwnerRole ?: "?"}," +
                "mode=${result.nearestVisibleAncestorMode ?: "?"})"
        }
        val mountSummary = if (result.mountPointCategory != null && result.mountFsType != null) {
            "${result.mountPointCategory} ${result.mountFsType}"
        } else {
            mountOf(path.absolutePath, mounts)
        }
        return "category=${result.pathCategory}, $statSummary, mount=$mountSummary"
    }

    /**
     * 执行完整 PI 初始化路径诊断。
     * 每次调用严格递增 [setupAttemptSeq]，防止跨 Binder 读到上一轮的陈旧缓存。
     */
    fun diagnoseSetup(
        piRoot: String?,
        logDir: String?,
        piDebugDir: String? = null,
        side: String = "remote",
        probe: FsProbe = DefaultFsProbe,
    ): SetupDiagnosisReport {
        val attemptSeq = setupAttemptSeq.incrementAndGet()
        val identity = runCatching { probe.processIdentity(side) }
            .getOrElse { ProcessIdentity(processSide = side) }
        val mounts = runCatching { probe.readMountInfo() }.getOrDefault(emptyList())

        if (piRoot.isNullOrBlank()) {
            return SetupDiagnosisReport(
                setupAttemptSeq = attemptSeq,
                side = side,
                outcome = "FAILED",
                errorCode = ERROR_PI_ROOT_UNAVAILABLE,
                piReady = false,
                entryReadable = false,
                logDirWritable = false,
                piDebugDirWritable = false,
                logDirDegraded = false,
                identity = identity,
                piRootProbe = PathProbeResult(
                    targetRole = "pi_root",
                    pathCategory = "empty",
                    statOk = false,
                    errno = 22,
                    errnoName = "EINVAL",
                ),
                nextAction = "VERIFY_PI_UNPACK_AND_STORAGE_ACCESS",
            )
        }

        val normalizedRoot = normalizePath(piRoot)
        val rootProbe = probePath(
            targetRole = "pi_root",
            rawPath = normalizedRoot,
            mounts = mounts,
            probe = probe,
            checkDirListable = true,
            checkFileReadable = false,
            checkDirWritable = false,
        )

        if (!rootProbe.statOk || !rootProbe.isDirectory || rootProbe.readable == false) {
            val effectiveRootProbe = if (rootProbe.statOk && !rootProbe.isDirectory && rootProbe.errnoName == null) {
                rootProbe.copy(errno = 20, errnoName = "ENOTDIR")
            } else {
                rootProbe
            }
            return SetupDiagnosisReport(
                setupAttemptSeq = attemptSeq,
                side = side,
                outcome = "FAILED",
                errorCode = ERROR_PI_ROOT_UNAVAILABLE,
                piReady = false,
                entryReadable = false,
                logDirWritable = false,
                piDebugDirWritable = false,
                logDirDegraded = false,
                identity = identity,
                piRootProbe = effectiveRootProbe,
                nextAction = "VERIFY_PI_UNPACK_AND_STORAGE_ACCESS",
            )
        }

        val entryPath = joinChildPath(normalizedRoot, ENTRY_FILE_NAME)
        val entryProbe = probePath(
            targetRole = "pi_entry",
            rawPath = entryPath,
            mounts = mounts,
            probe = probe,
            checkDirListable = false,
            checkFileReadable = true,
            checkDirWritable = false,
        )
        val entryOk = entryProbe.statOk && entryProbe.isRegularFile && entryProbe.readable == true
        if (!entryOk) {
            val effectiveEntryProbe = if (entryProbe.statOk && !entryProbe.isRegularFile && entryProbe.errnoName == null) {
                entryProbe.copy(errno = 21, errnoName = "EISDIR")
            } else {
                entryProbe
            }
            return SetupDiagnosisReport(
                setupAttemptSeq = attemptSeq,
                side = side,
                outcome = "FAILED",
                errorCode = ERROR_PI_ENTRY_UNREADABLE,
                piReady = false,
                entryReadable = false,
                logDirWritable = false,
                piDebugDirWritable = false,
                logDirDegraded = false,
                identity = identity,
                piRootProbe = rootProbe,
                entryProbe = effectiveEntryProbe,
                nextAction = "REINSTALL_OR_REPAIR_PI_RESOURCE",
            )
        }

        // 走到此处 PI 根与入口文件均已确认可用；后续日志目录检查结果只允许降级，绝不推翻 piReady=true
        val logProbe = logDir?.takeIf { it.isNotBlank() }?.let { rawLogDir ->
            probePath(
                targetRole = "log_dir",
                rawPath = normalizePath(rawLogDir),
                mounts = mounts,
                probe = probe,
                checkDirListable = false,
                checkFileReadable = false,
                checkDirWritable = true,
            )
        }
        val resolvedPiDebugDir = piDebugDir?.takeIf { it.isNotBlank() } ?: joinChildPath(normalizedRoot, PI_DEBUG_DIR_NAME)
        val piDebugProbe = probePath(
            targetRole = "pi_debug_dir",
            rawPath = normalizePath(resolvedPiDebugDir),
            mounts = mounts,
            probe = probe,
            checkDirListable = false,
            checkFileReadable = false,
            checkDirWritable = true,
        )

        val logDirWritable = logProbe?.writable == true
        val piDebugDirWritable = piDebugProbe.writable == true
        val logDirMissingOrUnwritable = logProbe == null || !logDirWritable
        val logDirDegraded = logDirMissingOrUnwritable || !piDebugDirWritable
        val degradedReason = when {
            logDirMissingOrUnwritable && !piDebugDirWritable -> "BOTH_LOG_DIRS_UNWRITABLE"
            logDirMissingOrUnwritable -> "LOG_DIR_UNWRITABLE"
            !piDebugDirWritable -> "PI_DEBUG_DIR_UNWRITABLE"
            else -> null
        }

        return SetupDiagnosisReport(
            setupAttemptSeq = attemptSeq,
            side = side,
            outcome = if (logDirDegraded) "DEGRADED" else "SUCCEEDED",
            errorCode = if (logDirDegraded) ERROR_LOG_DIR_UNWRITABLE else null,
            piReady = true,
            entryReadable = true,
            logDirWritable = logDirWritable,
            piDebugDirWritable = piDebugDirWritable,
            logDirDegraded = logDirDegraded,
            degradedReason = degradedReason,
            identity = identity,
            piRootProbe = rootProbe,
            entryProbe = entryProbe,
            logDirProbe = logProbe,
            piDebugDirProbe = piDebugProbe,
            nextAction = if (logDirDegraded) "FALLBACK_TO_APP_INTERNAL_OR_MEMORY_SUMMARY" else null,
        )
    }

    /** 主应用侧对同一 PI 与日志目录做本地对照探针，供对比特权侧视图差异 */
    fun probeLocal(piRoot: File?, logDir: File?): SetupDiagnosisReport = diagnoseSetup(
        piRoot = piRoot?.absolutePath,
        logDir = logDir?.absolutePath,
        piDebugDir = piRoot?.let { File(it, PI_DEBUG_DIR_NAME).absolutePath },
        side = "app",
    )

    /** 对比主应用侧与远端特权侧的诊断结果，定位单侧存储挂载/权限分歧 */
    fun compare(
        appSide: SetupDiagnosisReport,
        remoteSide: SetupDiagnosisReport,
    ): SetupDiagnosisComparison {
        val divergence = when {
            remoteSide.unknownReason != null -> "LEGACY_REMOTE_UNKNOWN"
            appSide.piReady && !remoteSide.piReady -> DIVERGENCE_REMOTE_ONLY_PI_UNAVAILABLE
            !appSide.piReady && !remoteSide.piReady -> "APP_AND_REMOTE_PI_UNAVAILABLE"
            !appSide.piReady && remoteSide.piReady -> "APP_ONLY_PI_UNAVAILABLE"
            remoteSide.logDirDegraded || appSide.logDirDegraded -> "LOG_DIR_ONLY_DEGRADED"
            else -> "NONE"
        }
        val effectiveErrorCode = when {
            !remoteSide.piReady -> remoteSide.errorCode ?: ERROR_PI_ROOT_UNAVAILABLE
            remoteSide.logDirDegraded -> ERROR_LOG_DIR_UNWRITABLE
            else -> null
        }
        val effectiveOutcome = when {
            !remoteSide.piReady -> "FAILED"
            remoteSide.logDirDegraded -> "DEGRADED"
            else -> "SUCCEEDED"
        }
        return SetupDiagnosisComparison(
            appSide = appSide,
            remoteSide = remoteSide,
            divergence = divergence,
            effectiveErrorCode = effectiveErrorCode,
            effectiveOutcome = effectiveOutcome,
        )
    }

    /** 解析远端返回的诊断 JSON；旧版特权进程返回空串或非法 JSON 时安全降级，缺失值保持 null 绝不填 0 */
    fun parseSetupDiagnosis(rawJson: String?): SetupDiagnosisReport {
        if (rawJson.isNullOrBlank()) {
            return SetupDiagnosisReport(
                setupAttemptSeq = null,
                side = "remote",
                outcome = "UNKNOWN",
                errorCode = null,
                piReady = false,
                entryReadable = false,
                logDirWritable = false,
                piDebugDirWritable = false,
                logDirDegraded = false,
                unknownReason = UNKNOWN_LEGACY_REMOTE,
            )
        }
        return runCatching {
            json.decodeFromString(SetupDiagnosisReport.serializer(), rawJson)
        }.getOrElse {
            SetupDiagnosisReport(
                setupAttemptSeq = null,
                side = "remote",
                outcome = "UNKNOWN",
                errorCode = null,
                piReady = false,
                entryReadable = false,
                logDirWritable = false,
                piDebugDirWritable = false,
                logDirDegraded = false,
                unknownReason = UNKNOWN_MALFORMED_REMOTE,
            )
        }
    }

    /** mountinfo 里覆盖 [path] 的最深挂载点及其文件系统类型 */
    internal fun mountOf(path: String, mountInfo: List<String>): String {
        val pair = mountPairOf(path, mountInfo) ?: return "?"
        return "${pair.first} ${pair.second}"
    }

    private fun mountPairOf(path: String, mountInfo: List<String>): Pair<String, String>? {
        var best: Pair<String, String>? = null
        for (line in mountInfo) {
            val fields = line.split(' ')
            val point = fields.getOrNull(4) ?: continue
            val separator = fields.indexOf("-")
            val fsType = fields.getOrNull(separator + 1)?.takeIf { separator > 4 } ?: continue
            val covers = point == "/" || path == point || path.startsWith("$point/")
            if (covers && point.length >= (best?.first?.length ?: -1)) best = point to fsType
        }
        return best
    }

    private fun probePath(
        targetRole: String,
        rawPath: String,
        mounts: List<String>,
        probe: FsProbe,
        checkDirListable: Boolean,
        checkFileReadable: Boolean,
        checkDirWritable: Boolean,
    ): PathProbeResult {
        val category = pathCategoryOf(rawPath)
        val mountPair = mountPairOf(rawPath, mounts)
        val mountPointSanitized = mountPair?.first?.let(::sanitizeMountPoint)
        val mountFs = mountPair?.second

        // 写探针允许目录尚不存在时先建目录再探测，因此先执行 ensureAndTestWritable 再 stat
        val writeAccess = if (checkDirWritable) probe.ensureAndTestWritable(rawPath) else null
        val stat = probe.stat(rawPath)

        return when (stat) {
            is FsStatResult.Ok -> {
                var readable: Boolean? = null
                var accessErrno: Int? = null
                var accessErrnoName: String? = null

                if (checkDirListable && stat.isDirectory) {
                    when (val listRes = probe.canListDir(rawPath)) {
                        FsAccessResult.Allowed -> readable = true
                        is FsAccessResult.Denied -> {
                            readable = false
                            accessErrno = listRes.errno
                            accessErrnoName = listRes.errnoName
                        }
                    }
                } else if (checkFileReadable && stat.isRegularFile) {
                    when (val readRes = probe.canReadFile(rawPath)) {
                        FsAccessResult.Allowed -> readable = true
                        is FsAccessResult.Denied -> {
                            readable = false
                            accessErrno = readRes.errno
                            accessErrnoName = readRes.errnoName
                        }
                    }
                }

                val writable: Boolean? = when (writeAccess) {
                    null -> null
                    FsAccessResult.Allowed -> true
                    is FsAccessResult.Denied -> {
                        if (accessErrnoName == null) {
                            accessErrno = writeAccess.errno
                            accessErrnoName = writeAccess.errnoName
                        }
                        false
                    }
                }

                PathProbeResult(
                    targetRole = targetRole,
                    pathCategory = category,
                    targetExists = true,
                    isDirectory = stat.isDirectory,
                    isRegularFile = stat.isRegularFile,
                    isSymlink = stat.isSymlink,
                    statOk = true,
                    modeOctal = stat.modeOctal,
                    ownerRole = stat.ownerRole,
                    groupRole = stat.groupRole,
                    readable = readable,
                    writable = writable,
                    accessErrno = accessErrno,
                    accessErrnoName = accessErrnoName,
                    mountFsType = mountFs,
                    mountPointCategory = mountPointSanitized,
                )
            }

            is FsStatResult.Error -> {
                val ancestor = findNearestVisibleAncestor(rawPath, probe)
                val writable: Boolean? = when (writeAccess) {
                    null -> null
                    FsAccessResult.Allowed -> true
                    is FsAccessResult.Denied -> false
                }
                val accessErr = writeAccess as? FsAccessResult.Denied
                PathProbeResult(
                    targetRole = targetRole,
                    pathCategory = category,
                    targetExists = false,
                    isDirectory = false,
                    isRegularFile = false,
                    isSymlink = false,
                    statOk = false,
                    errno = stat.errno,
                    errnoName = stat.errnoName,
                    writable = writable,
                    accessErrno = accessErr?.errno,
                    accessErrnoName = accessErr?.errnoName,
                    nearestVisibleAncestorCategory = ancestor?.category,
                    nearestVisibleAncestorDepthUp = ancestor?.depthUp,
                    nearestVisibleAncestorMode = ancestor?.modeOctal,
                    nearestVisibleAncestorOwnerRole = ancestor?.ownerRole,
                    mountFsType = mountFs,
                    mountPointCategory = mountPointSanitized,
                )
            }
        }
    }

    private data class AncestorInfo(
        val category: String,
        val depthUp: Int,
        val modeOctal: String?,
        val ownerRole: String,
    )

    private fun findNearestVisibleAncestor(rawPath: String, probe: FsProbe): AncestorInfo? {
        var current = parentPathOf(rawPath)
        var depth = 1
        while (current != null && depth <= 32) {
            val st = probe.stat(current)
            if (st is FsStatResult.Ok) {
                return AncestorInfo(
                    category = pathCategoryOf(current),
                    depthUp = depth,
                    modeOctal = st.modeOctal,
                    ownerRole = st.ownerRole,
                )
            }
            val next = parentPathOf(current)
            if (next == current) break
            current = next
            depth++
        }
        return null
    }

    internal fun uidRoleOf(uid: Int): String = when {
        uid < 0 -> "unknown"
        uid == 0 -> "root"
        uid == 1000 -> "system"
        uid == 2000 -> "shell"
        uid in STORAGE_GROUP_IDS -> "storage_group"
        uid >= 10_000 -> "app"
        else -> "other"
    }

    internal fun userSpaceOf(uid: Int): String = when {
        uid < 0 -> "unknown"
        (uid / 100_000) == 0 -> "primary"
        else -> "secondary_or_clone"
    }

    internal fun pathCategoryOf(rawPath: String?): String {
        if (rawPath.isNullOrBlank()) return "empty"
        val normalized = normalizePath(rawPath)
        return when {
            normalized.contains("/Android/data/") || normalized.endsWith("/Android/data") -> "external_app_data"
            normalized.startsWith("/data/user/") || normalized.startsWith("/data/data/") -> "internal_app_data"
            normalized.startsWith("/data/local/tmp") || normalized.startsWith("/tmp") -> "tmp"
            normalized.startsWith("/storage/") || normalized.startsWith("/sdcard") -> "external_shared"
            else -> "other"
        }
    }

    private fun sanitizeMountPoint(point: String): String {
        val normalized = normalizePath(point)
        val idx = normalized.indexOf("/Android/data/")
        val clipped = if (idx >= 0) normalized.substring(0, idx + "/Android/data".length) else normalized
        return clipped.replace(longDigitsRegex, "[ID]")
    }

    private fun normalizePath(path: String): String {
        val slash = path.replace('\\', '/')
        return if (slash.length > 1) slash.trimEnd('/') else slash
    }

    private fun joinChildPath(parent: String, child: String): String {
        val base = normalizePath(parent)
        return if (base == "/") "/$child" else "$base/$child"
    }

    private fun parentPathOf(path: String): String? {
        val normalized = normalizePath(path)
        if (normalized == "/" || normalized.isEmpty()) return null
        val slash = normalized.lastIndexOf('/')
        if (slash < 0) return null
        if (slash == 0) return "/"
        // Windows 盘符根目录（如 C:/）在 JVM 单测下终止上溯
        val candidate = normalized.substring(0, slash)
        return if (candidate.length == 2 && candidate[1] == ':') null else candidate
    }

    private val STORAGE_GROUP_IDS = setOf(1015, 1023, 1028, 1077, 1078, 1079)

    private object DefaultFsProbe : FsProbe {
        override fun processIdentity(side: String): ProcessIdentity {
            val uid = runCatching { Os.getuid() }.getOrElse { -1 }
            val gid = runCatching { Os.getgid() }.getOrElse { -1 }
            return ProcessIdentity(
                uidRole = uidRoleOf(uid),
                gidRole = uidRoleOf(gid),
                userSpace = userSpaceOf(uid),
                processSide = side,
            )
        }

        override fun readMountInfo(): List<String> =
            runCatching { File("/proc/self/mountinfo").readLines() }.getOrDefault(emptyList())

        override fun stat(path: String): FsStatResult {
            try {
                val st = Os.stat(path)
                val lstatIsLink = runCatching { OsConstants.S_ISLNK(Os.lstat(path).st_mode) }.getOrDefault(false)
                val mode = st.st_mode
                return FsStatResult.Ok(
                    isDirectory = OsConstants.S_ISDIR(mode),
                    isRegularFile = OsConstants.S_ISREG(mode),
                    isSymlink = lstatIsLink,
                    modeOctal = "0${Integer.toOctalString(mode and 0xfff)}",
                    ownerRole = uidRoleOf(st.st_uid),
                    groupRole = uidRoleOf(st.st_gid),
                )
            } catch (e: ErrnoException) {
                return FsStatResult.Error(
                    errno = e.errno,
                    errnoName = resolveErrnoName(e.errno),
                    detail = e.message.orEmpty(),
                )
            } catch (_: Throwable) {
                // 纯 JVM 单元测试无 Android Os.stat 实现，安全回退到 java.io/nio 探针
                return fallbackJvmStat(path)
            }
        }

        override fun canListDir(path: String): FsAccessResult {
            val dir = File(path)
            if (!dir.exists()) return FsAccessResult.Denied(2, "ENOENT", "missing")
            if (!dir.isDirectory) return FsAccessResult.Denied(20, "ENOTDIR", "not a directory")
            return try {
                if (dir.list() != null) {
                    FsAccessResult.Allowed
                } else {
                    FsAccessResult.Denied(13, "EACCES", "list returned null")
                }
            } catch (e: Throwable) {
                mapThrowableToDenied(e)
            }
        }

        override fun canReadFile(path: String): FsAccessResult {
            val file = File(path)
            if (!file.exists()) return FsAccessResult.Denied(2, "ENOENT", "missing")
            if (file.isDirectory) return FsAccessResult.Denied(21, "EISDIR", "is directory")
            return try {
                FileInputStream(file).use { stream ->
                    stream.read()
                }
                FsAccessResult.Allowed
            } catch (e: Throwable) {
                mapThrowableToDenied(e)
            }
        }

        override fun ensureAndTestWritable(path: String): FsAccessResult {
            val dir = File(path)
            if (dir.exists() && !dir.isDirectory) {
                return FsAccessResult.Denied(20, "ENOTDIR", "occupied by non-directory")
            }
            if (!dir.exists() && !dir.mkdirs() && !dir.isDirectory) {
                // 重新 stat 获取失败 errno，区分 EACCES/EROFS/ENOENT
                val st = stat(path)
                return if (st is FsStatResult.Error) {
                    FsAccessResult.Denied(st.errno, st.errnoName, st.detail)
                } else {
                    FsAccessResult.Denied(13, "EACCES", "mkdirs failed")
                }
            }
            val probeFile = File(dir, ".petit_write_probe_${System.nanoTime()}")
            return try {
                probeFile.writeBytes(byteArrayOf(0x31))
                probeFile.delete()
                FsAccessResult.Allowed
            } catch (e: Throwable) {
                runCatching { probeFile.delete() }
                mapThrowableToDenied(e)
            }
        }

        private fun fallbackJvmStat(path: String): FsStatResult {
            val file = File(path)
            if (!file.exists()) {
                return FsStatResult.Error(2, "ENOENT", "No such file or directory")
            }
            val isSymlink = runCatching { Files.isSymbolicLink(file.toPath()) }.getOrDefault(false)
            return FsStatResult.Ok(
                isDirectory = file.isDirectory,
                isRegularFile = file.isFile,
                isSymlink = isSymlink,
                modeOctal = null,
                ownerRole = "unknown",
                groupRole = "unknown",
            )
        }

        private fun mapThrowableToDenied(error: Throwable): FsAccessResult.Denied {
            val errnoEx = findErrnoCause(error)
            if (errnoEx != null) {
                return FsAccessResult.Denied(
                    errno = errnoEx.errno,
                    errnoName = resolveErrnoName(errnoEx.errno),
                    detail = errnoEx.message.orEmpty(),
                )
            }
            return when (error) {
                is AccessDeniedException, is SecurityException -> FsAccessResult.Denied(13, "EACCES", error.message.orEmpty())
                is NoSuchFileException -> FsAccessResult.Denied(2, "ENOENT", error.message.orEmpty())
                is NotDirectoryException -> FsAccessResult.Denied(20, "ENOTDIR", error.message.orEmpty())
                is IOException -> {
                    val msg = error.message.orEmpty()
                    when {
                        msg.contains("Read-only", ignoreCase = true) -> FsAccessResult.Denied(30, "EROFS", msg)
                        msg.contains("Permission denied", ignoreCase = true) -> FsAccessResult.Denied(13, "EACCES", msg)
                        msg.contains("No space", ignoreCase = true) -> FsAccessResult.Denied(28, "ENOSPC", msg)
                        else -> FsAccessResult.Denied(5, "EIO", msg)
                    }
                }
                else -> FsAccessResult.Denied(null, "UNKNOWN", error.message.orEmpty())
            }
        }

        private fun findErrnoCause(error: Throwable): ErrnoException? {
            var current: Throwable? = error
            var depth = 0
            while (current != null && depth < 8) {
                if (current is ErrnoException) return current
                current = current.cause
                depth++
            }
            return null
        }

        private fun resolveErrnoName(errno: Int): String {
            val fromOs = runCatching { OsConstants.errnoName(errno) }.getOrNull()
            if (!fromOs.isNullOrBlank()) return fromOs
            return when (errno) {
                1 -> "EPERM"
                2 -> "ENOENT"
                5 -> "EIO"
                13 -> "EACCES"
                20 -> "ENOTDIR"
                21 -> "EISDIR"
                22 -> "EINVAL"
                28 -> "ENOSPC"
                30 -> "EROFS"
                40 -> "ELOOP"
                else -> "ERRNO_$errno"
            }
        }
    }
}
