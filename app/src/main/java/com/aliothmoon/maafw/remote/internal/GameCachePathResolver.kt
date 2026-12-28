package com.aliothmoon.maafw.remote.internal

import android.os.Process
import com.aliothmoon.maafw.config.GameServerPackageResolver
import com.aliothmoon.maafw.root.RootUserService
import com.aliothmoon.maafw.runner.PetitAgentEnv
import com.aliothmoon.maafw.runner.RuntimeTaskPayload
import com.aliothmoon.maafw.third.Ln
import kotlinx.serialization.json.JsonObject
import kotlinx.serialization.json.JsonPrimitive
import kotlinx.serialization.json.contentOrNull
import java.io.File

/**
 * Shizuku / Root 双通道动态游戏地图缓存路径解析器。
 *
 * 在特权进程侧实时解析 `(packageName, userId, storageRoot)` 三元组，
 * 彻底取代 C++ 侧写死 `user 0` 与固定路径的脆弱假设，也避免从 `/data/app/.../base.apk`
 * 错误反推外部存储卷或用户空间。全程严格只读、带超时、零异常穿透。
 */
internal object GameCachePathResolver {

    /** 使用 `|` 分隔多候选缓存目录，天然避免与 Android 路径字符及 Windows 盘符 `:` 冲突。 */
    const val CACHE_ROOT_SEPARATOR = "|"

    private const val TAG = "GameCachePathResolver"
    private const val SHELL_TIMEOUT_MS = 1_500L
    private const val MAX_VERIFIED_ROOTS = 8
    private const val MAX_PROBE_ENTRIES = 64

    private val USER_INFO_REGEX = Regex("""UserInfo\{(\d+):""")
    private val DUMPSYS_USER_LINE_REGEX = Regex("""^\s*User\s+(\d+)\s*:(.*)$""")
    private val SAFE_VOLUME_UUID_REGEX = Regex("""^[A-Za-z0-9._-]{1,128}$""")

    private val DEFAULT_GAME_PACKAGES = listOf(
        GameServerPackageResolver.OFFICIAL_GAME_PACKAGE,
        GameServerPackageResolver.BILIBILI_GAME_PACKAGE,
        GameServerPackageResolver.GLOBAL_GAME_PACKAGE,
    )

    data class MountedVolume(
        val storageRoot: String,
        val userId: Int? = null,
        val isPublic: Boolean = false,
        val isGenericEmulated: Boolean = false,
    )

    data class CandidateCacheDir(
        val path: String,
        val userId: Int,
        val packageName: String,
    )

    data class CacheDirProbe(
        val hasNavmesh: Boolean,
        val hasBlockTerrainInfo: Boolean,
        val latestMtimeMs: Long = 0L,
    ) {
        val hasAny: Boolean get() = hasNavmesh || hasBlockTerrainInfo
        val hasBoth: Boolean get() = hasNavmesh && hasBlockTerrainInfo
    }

    data class ResolvedGameCache(
        val packageName: String?,
        val userId: Int,
        val cacheRoots: List<String>,
    )

    interface ProbeGateway {
        fun processUid(): Int
        fun callerUserId(): Int
        fun shellExecOutput(command: String, timeoutMs: Long): RemoteUtils.ShellExecResult
        fun env(name: String): String?
        fun probeCacheDir(path: String): CacheDirProbe
        fun isPackageInstalledFallback(packageName: String, userId: Int): Boolean
    }

    /** 校验合法 Android 包名（与 C++ `is_valid_android_package_name` 保持严格一致，杜绝命令注入）。 */
    fun isValidPackageName(pkg: String?): Boolean {
        if (pkg == null || pkg.length !in 3..128) return false
        if (pkg.first() == '.' || pkg.last() == '.') return false
        var hasDot = false
        var prevDot = false
        for (ch in pkg) {
            val ok = (ch in 'a'..'z') || (ch in 'A'..'Z') || (ch in '0'..'9') || ch == '_' || ch == '.'
            if (!ok) return false
            if (ch == '.') {
                if (prevDot) return false
                hasDot = true
                prevDot = true
            } else {
                prevDot = false
            }
        }
        return hasDot
    }

    /**
     * 从本轮 `piEnv` 与任务 `pipelineOverrides` 提取配置包名（若有），用于先于默认三服定位目标客户端。
     */
    fun extractConfiguredPackage(
        piEnv: Map<String, String>,
        tasks: List<RuntimeTaskPayload>,
    ): String? {
        normalizeValidPackage(piEnv[PetitAgentEnv.KEY_GAME_PACKAGE])?.let { return it }
        for (task in tasks) {
            for (overrideObj in task.pipelineOverrides) {
                extractPackageFromOverride(overrideObj)?.let { return it }
            }
        }
        return null
    }

    private fun extractPackageFromOverride(obj: JsonObject): String? {
        for ((_, value) in obj) {
            val node = value as? JsonObject ?: continue
            val direct = (node["package"] as? JsonPrimitive)?.contentOrNull
            normalizeValidPackage(direct)?.let { return it }
            val customParam = node["custom_action_param"] as? JsonObject
            val nested = (customParam?.get("package") as? JsonPrimitive)?.contentOrNull
            normalizeValidPackage(nested)?.let { return it }
        }
        return null
    }

    /** 按看门狗活跃包 -> 配置包 -> 已安装三服 -> 其余三服生成去重候选包列表。 */
    fun buildCandidatePackages(
        watchdogPackage: String?,
        configuredPackage: String?,
        installedPackages: Set<String> = emptySet(),
    ): List<String> {
        val out = LinkedHashSet<String>()
        normalizeValidPackage(watchdogPackage)?.let { out.add(it) }
        normalizeValidPackage(configuredPackage)?.let { out.add(it) }
        if (installedPackages.isNotEmpty()) {
            DEFAULT_GAME_PACKAGES.filter { it in installedPackages }.forEach { out.add(it) }
        }
        DEFAULT_GAME_PACKAGES.forEach { out.add(it) }
        return out.toList()
    }

    /**
     * 解析 `pm list users` 输出，提取所有合法非负 `userId`；`running` 状态用户排在前列并去重。
     */
    fun parseUsersOutput(output: String): List<Int> {
        if (output.isBlank()) return emptyList()
        val running = LinkedHashSet<Int>()
        val others = LinkedHashSet<Int>()
        for (line in output.lineSequence()) {
            val m = USER_INFO_REGEX.find(line) ?: continue
            val uid = m.groupValues[1].toIntOrNull()?.takeIf { it in 0..999_999 } ?: continue
            if (line.contains("running", ignoreCase = true)) {
                running.add(uid)
            } else {
                others.add(uid)
            }
        }
        val out = LinkedHashSet<Int>(running.size + others.size)
        out.addAll(running)
        out.addAll(others)
        return out.toList()
    }

    /** 解析 `am get-current-user` 输出的当前前台用户 ID。 */
    fun parseCurrentUserId(output: String): Int? {
        val trimmed = output.trim()
        if (trimmed.isEmpty()) return null
        val firstLine = trimmed.lineSequence().firstOrNull()?.trim().orEmpty()
        return firstLine.toIntOrNull()?.takeIf { it in 0..999_999 }
    }

    /**
     * 解析 `dumpsys package <pkg>` 输出，收集该包 `installed=true` 的所有用户 ID。
     * 同时兼容同行的 `User 0: ... installed=true` 与极少数 ROM 换行的缩进格式。
     */
    fun parseInstalledUsersFromDumpsys(output: String): List<Int> {
        if (output.isBlank()) return emptyList()
        val installed = LinkedHashSet<Int>()
        var currentUser: Int? = null
        var decidedCurrent = false
        for (line in output.lineSequence()) {
            val userMatch = DUMPSYS_USER_LINE_REGEX.find(line)
            if (userMatch != null) {
                val uid = userMatch.groupValues[1].toIntOrNull()?.takeIf { it in 0..999_999 }
                val tail = userMatch.groupValues[2]
                currentUser = uid
                decidedCurrent = false
                if (uid != null) {
                    if (tail.contains("installed=true")) {
                        installed.add(uid)
                        decidedCurrent = true
                    } else if (tail.contains("installed=false")) {
                        decidedCurrent = true
                    }
                }
                continue
            }
            val uid = currentUser ?: continue
            if (decidedCurrent) continue
            // 遇到新的非缩进段落头时结束当前 User 块扫描
            if (line.isNotEmpty() && !line[0].isWhitespace()) {
                currentUser = null
                continue
            }
            if (line.contains("installed=true")) {
                installed.add(uid)
                decidedCurrent = true
            } else if (line.contains("installed=false")) {
                decidedCurrent = true
            }
        }
        return installed.toList()
    }

    /**
     * 综合已安装用户池与运行上下文排序用户优先级：
     * 优先 `callerUserId -> currentUserId -> 0 -> 其余用户`；当 `installedUsers` 非空时仅在该池内排序，
     * 防止多开分身误读主用户 0 另一账号的地形缓存。
     */
    fun prioritizeUserIds(
        installedUsers: List<Int>,
        allUsers: List<Int>,
        callerUserId: Int,
        currentUserId: Int?,
    ): List<Int> {
        val pool = LinkedHashSet<Int>()
        if (installedUsers.isNotEmpty()) {
            installedUsers.filter { it in 0..999_999 }.forEach { pool.add(it) }
        } else {
            allUsers.filter { it in 0..999_999 }.forEach { pool.add(it) }
            if (callerUserId in 0..999_999) pool.add(callerUserId)
            if (currentUserId != null && currentUserId in 0..999_999) pool.add(currentUserId)
            pool.add(0)
        }
        if (pool.isEmpty()) {
            pool.add(callerUserId.coerceAtLeast(0))
            pool.add(0)
        }

        val ordered = LinkedHashSet<Int>()
        if (callerUserId in pool) ordered.add(callerUserId)
        if (currentUserId != null && currentUserId in pool) ordered.add(currentUserId)
        if (0 in pool) ordered.add(0)
        pool.sorted().forEach { ordered.add(it) }
        return ordered.toList()
    }

    /**
     * 解析 `sm list-volumes all` 输出，提取所有处于 `mounted` 状态的 emulated 卷与 public 外置卷。
     */
    fun parseVolumesOutput(output: String): List<MountedVolume> {
        if (output.isBlank()) return emptyList()
        val volumes = mutableListOf<MountedVolume>()
        val seenRoots = HashSet<String>()
        for (rawLine in output.lineSequence()) {
            val tokens = rawLine.trim().split(Regex("""\s+""")).filter { it.isNotEmpty() }
            if (tokens.size < 2) continue
            val id = tokens[0]
            val state = tokens[1]
            if (!state.equals("mounted", ignoreCase = true)) continue
            val uuid = tokens.getOrNull(2)

            when {
                id == "emulated" -> {
                    val root = "/storage/emulated/0"
                    if (seenRoots.add("$root#generic")) {
                        volumes.add(
                            MountedVolume(
                                storageRoot = root,
                                userId = 0,
                                isPublic = false,
                                isGenericEmulated = true,
                            ),
                        )
                    }
                }
                id.startsWith("emulated;") -> {
                    val uid = id.substringAfter(';').toIntOrNull()?.takeIf { it in 0..999_999 } ?: continue
                    val root = "/storage/emulated/$uid"
                    if (seenRoots.add(root)) {
                        volumes.add(MountedVolume(storageRoot = root, userId = uid, isPublic = false))
                    }
                }
                id.startsWith("public") -> {
                    if (uuid.isNullOrBlank() || uuid.equals("null", ignoreCase = true)) continue
                    if (!SAFE_VOLUME_UUID_REGEX.matches(uuid) || uuid.contains("..")) continue
                    val root = "/storage/$uuid"
                    if (seenRoots.add(root)) {
                        volumes.add(MountedVolume(storageRoot = root, userId = null, isPublic = true))
                    }
                }
            }
        }
        return volumes
    }

    /**
     * 为指定 `(packageName, userIds, mountedVolumes)` 生成按优先级去重后的候选 `files` 目录列表。
     * - Shizuku (`uid=2000`) 仅枚举外部存储卷，不盲探必然无权的 `/data/media` 与 `/data/user`；
     * - Root (`uid=0`, `--preserve-root`) 额外追加 `/data/media/<uid>` 与 `/data/user/<uid>`。
     */
    fun buildCandidateCacheDirs(
        packageName: String,
        userIds: List<Int>,
        mountedVolumes: List<MountedVolume>,
        processUid: Int,
        androidStorageEnv: String? = null,
        externalStorageEnv: String? = null,
    ): List<CandidateCacheDir> {
        if (!isValidPackageName(packageName)) return emptyList()
        val effectiveUsers = userIds.filter { it in 0..999_999 }.distinct().ifEmpty { listOf(0) }
        val result = mutableListOf<CandidateCacheDir>()
        val seenPaths = HashSet<String>()

        fun addDir(rawPath: String, uid: Int) {
            val normalized = normalizeUnixPath(rawPath) ?: return
            if (seenPaths.add(normalized)) {
                result.add(CandidateCacheDir(path = normalized, userId = uid, packageName = packageName))
            }
        }

        val cleanAndroidStorage = normalizeAbsoluteRoot(androidStorageEnv)
        val cleanExternalStorage = normalizeAbsoluteRoot(externalStorageEnv)
        val publicVolumes = mountedVolumes.filter { it.isPublic }

        for (uid in effectiveUsers) {
            // 1. sm list-volumes 中明确挂载的该用户 emulated 卷
            mountedVolumes
                .filter { !it.isPublic && (it.userId == uid || it.isGenericEmulated) }
                .forEach { vol ->
                    val storageRoot = if (vol.isGenericEmulated) "/storage/emulated/$uid" else vol.storageRoot
                    addDir("$storageRoot/Android/data/$packageName/files", uid)
                }

            // 2. 环境变量与标准 emulated 兜底根
            if (cleanAndroidStorage != null) {
                addDir("$cleanAndroidStorage/emulated/$uid/Android/data/$packageName/files", uid)
            }
            addDir("/storage/emulated/$uid/Android/data/$packageName/files", uid)

            if (uid == 0) {
                if (cleanExternalStorage != null) {
                    addDir("$cleanExternalStorage/Android/data/$packageName/files", uid)
                }
                addDir("/storage/self/primary/Android/data/$packageName/files", uid)
            }

            // 3. 已挂载的 public 外置存储卷
            for (pub in publicVolumes) {
                addDir("${pub.storageRoot}/Android/data/$packageName/files", uid)
            }

            // 4. 仅 Root (--preserve-root, uid==0) 额外探测 FUSE 后端与私有数据目录
            if (processUid == 0) {
                addDir("/data/media/$uid/Android/data/$packageName/files", uid)
                addDir("/data/user/$uid/$packageName/files", uid)
            }
        }
        return result
    }

    /**
     * 对候选目录执行实测存在性探测，并按「同时含 Navmesh+BlockTerrainInfo > 最新 mtime > 原优先级」排序。
     */
    fun selectVerifiedCacheDirs(
        candidates: List<CandidateCacheDir>,
        probe: (String) -> CacheDirProbe,
        maxResults: Int = MAX_VERIFIED_ROOTS,
    ): List<Pair<CandidateCacheDir, CacheDirProbe>> {
        if (candidates.isEmpty() || maxResults <= 0) return emptyList()
        data class IndexedHit(
            val index: Int,
            val candidate: CandidateCacheDir,
            val probe: CacheDirProbe,
        )

        val hits = mutableListOf<IndexedHit>()
        candidates.forEachIndexed { index, candidate ->
            val p = runCatching { probe(candidate.path) }.getOrNull() ?: return@forEachIndexed
            if (p.hasAny) {
                hits.add(IndexedHit(index = index, candidate = candidate, probe = p))
            }
        }
        return hits
            .sortedWith(
                compareByDescending<IndexedHit> { it.probe.hasBoth }
                    .thenByDescending { it.probe.latestMtimeMs }
                    .thenBy { it.index },
            )
            .take(maxResults)
            .map { it.candidate to it.probe }
    }

    /** 生产入口：使用特权进程本地网关执行动态解析，任何异常均安全降级返回空列表。 */
    fun resolve(
        watchdogPackage: String?,
        configuredPackage: String? = null,
    ): ResolvedGameCache = runCatching {
        resolveWithGateway(
            watchdogPackage = watchdogPackage,
            configuredPackage = configuredPackage,
            gateway = AndroidProbeGateway,
        )
    }.getOrElse { tr ->
        Ln.w("$TAG: dynamic resolve degraded safely: ${tr.message}")
        val fallbackPkg = normalizeValidPackage(watchdogPackage) ?: normalizeValidPackage(configuredPackage)
        val fallbackUser = runCatching { RootUserService.callerUserId() }.getOrDefault(0).coerceAtLeast(0)
        ResolvedGameCache(packageName = fallbackPkg, userId = fallbackUser, cacheRoots = emptyList())
    }

    /** 可注入网关的完整编排实现，供 JVM 单测完整覆及 Shizuku / Root / 多开分身 / 外置卷全路径。 */
    fun resolveWithGateway(
        watchdogPackage: String?,
        configuredPackage: String?,
        gateway: ProbeGateway,
    ): ResolvedGameCache {
        val processUid = runCatching { gateway.processUid() }.getOrDefault(-1)
        val callerUid = runCatching { gateway.callerUserId() }.getOrDefault(0).coerceAtLeast(0)

        val usersRes = runCatching { gateway.shellExecOutput("pm list users", SHELL_TIMEOUT_MS) }.getOrNull()
        val allUsers = if (usersRes != null && usersRes.exitCode == 0) parseUsersOutput(usersRes.output) else emptyList()

        val curUserRes = runCatching { gateway.shellExecOutput("am get-current-user", SHELL_TIMEOUT_MS) }.getOrNull()
        val currentUserId = if (curUserRes != null && curUserRes.exitCode == 0) parseCurrentUserId(curUserRes.output) else null

        val volumesRes = runCatching { gateway.shellExecOutput("sm list-volumes all", SHELL_TIMEOUT_MS) }.getOrNull()
        val mountedVolumes = if (volumesRes != null && volumesRes.exitCode == 0) {
            parseVolumesOutput(volumesRes.output)
        } else {
            emptyList()
        }

        val androidStorageEnv = runCatching { gateway.env("ANDROID_STORAGE") }.getOrNull()
        val externalStorageEnv = runCatching { gateway.env("EXTERNAL_STORAGE") }.getOrNull()

        val initialPackages = buildCandidatePackages(
            watchdogPackage = watchdogPackage,
            configuredPackage = configuredPackage,
        )
        val fallbackUserPool = prioritizeUserIds(
            installedUsers = emptyList(),
            allUsers = allUsers,
            callerUserId = callerUid,
            currentUserId = currentUserId,
        )

        val installedUsersByPkg = LinkedHashMap<String, List<Int>>()
        for (pkg in initialPackages) {
            if (!isValidPackageName(pkg)) continue
            val dumpRes = runCatching {
                gateway.shellExecOutput("dumpsys package $pkg", SHELL_TIMEOUT_MS)
            }.getOrNull()
            var installed = if (dumpRes != null && dumpRes.exitCode == 0) {
                parseInstalledUsersFromDumpsys(dumpRes.output)
            } else {
                emptyList()
            }
            if (installed.isEmpty()) {
                installed = fallbackUserPool.filter { uid ->
                    runCatching { gateway.isPackageInstalledFallback(pkg, uid) }.getOrDefault(false)
                }
            }
            if (installed.isNotEmpty()) {
                installedUsersByPkg[pkg] = installed
            }
        }

        val orderedPackages = buildCandidatePackages(
            watchdogPackage = watchdogPackage,
            configuredPackage = configuredPackage,
            installedPackages = installedUsersByPkg.keys,
        )

        val allCandidates = mutableListOf<CandidateCacheDir>()
        val seenPaths = HashSet<String>()
        var bestFallbackPkg: String? = normalizeValidPackage(watchdogPackage)
            ?: normalizeValidPackage(configuredPackage)
            ?: orderedPackages.firstOrNull { it in installedUsersByPkg }
        var bestFallbackUserId: Int = fallbackUserPool.firstOrNull() ?: callerUid

        for (pkg in orderedPackages) {
            val installedUsers = installedUsersByPkg[pkg].orEmpty()
            // 当已明确查到某些包已安装时，跳过未安装的默认服包，减少无关目录探测
            if (installedUsersByPkg.isNotEmpty() && installedUsers.isEmpty() &&
                pkg != normalizeValidPackage(watchdogPackage) &&
                pkg != normalizeValidPackage(configuredPackage)
            ) {
                continue
            }
            val prioritizedUsers = prioritizeUserIds(
                installedUsers = installedUsers,
                allUsers = allUsers,
                callerUserId = callerUid,
                currentUserId = currentUserId,
            )
            if (bestFallbackPkg == pkg && prioritizedUsers.isNotEmpty()) {
                bestFallbackUserId = prioritizedUsers.first()
            }
            val dirs = buildCandidateCacheDirs(
                packageName = pkg,
                userIds = prioritizedUsers,
                mountedVolumes = mountedVolumes,
                processUid = processUid,
                androidStorageEnv = androidStorageEnv,
                externalStorageEnv = externalStorageEnv,
            )
            for (d in dirs) {
                if (seenPaths.add(d.path)) {
                    allCandidates.add(d)
                }
            }
        }

        val verified = selectVerifiedCacheDirs(
            candidates = allCandidates,
            probe = { path -> gateway.probeCacheDir(path) },
            maxResults = MAX_VERIFIED_ROOTS,
        )
        if (verified.isNotEmpty()) {
            val primary = verified.first().first
            return ResolvedGameCache(
                packageName = primary.packageName,
                userId = primary.userId,
                cacheRoots = verified.map { it.first.path },
            )
        }
        return ResolvedGameCache(
            packageName = bestFallbackPkg,
            userId = bestFallbackUserId,
            cacheRoots = emptyList(),
        )
    }

    private fun normalizeValidPackage(raw: String?): String? {
        val norm = GameServerPackageResolver.normalizePackageName(raw) ?: return null
        return norm.takeIf { isValidPackageName(it) }
    }

    private fun normalizeAbsoluteRoot(raw: String?): String? {
        val trimmed = raw?.trim()?.trimEnd('/').orEmpty()
        if (trimmed.isEmpty() || !trimmed.startsWith("/") || trimmed.contains("..")) return null
        return trimmed
    }

    private fun normalizeUnixPath(raw: String): String? {
        val trimmed = raw.trim().replace(Regex("""/+"""), "/").trimEnd('/')
        if (trimmed.isEmpty() || !trimmed.startsWith("/") || trimmed.contains("..")) return null
        return trimmed
    }

    private object AndroidProbeGateway : ProbeGateway {
        override fun processUid(): Int = runCatching { Process.myUid() }.getOrDefault(-1)

        override fun callerUserId(): Int = runCatching { RootUserService.callerUserId() }.getOrDefault(0)

        override fun shellExecOutput(command: String, timeoutMs: Long): RemoteUtils.ShellExecResult =
            runCatching { RemoteUtils.shellExecOutput(command, timeoutMs) }
                .getOrElse { RemoteUtils.ShellExecResult(exitCode = -1, output = "") }

        override fun env(name: String): String? = runCatching { System.getenv(name) }.getOrNull()

        override fun probeCacheDir(path: String): CacheDirProbe {
            val root = File(path)
            if (!root.isDirectory) return CacheDirProbe(false, false, 0L)
            val navDir = File(root, "Navmesh")
            val btidDir = File(root, "BlockTerrainInfo")
            val hasNav = navDir.isDirectory && navDir.canRead()
            val hasBtid = btidDir.isDirectory && btidDir.canRead()
            if (!hasNav && !hasBtid) return CacheDirProbe(false, false, 0L)

            var maxMtime = maxOf(
                if (hasNav) navDir.lastModified() else 0L,
                if (hasBtid) btidDir.lastModified() else 0L,
            )
            for (sub in listOfNotNull(navDir.takeIf { hasNav }, btidDir.takeIf { hasBtid })) {
                maxMtime = maxOf(maxMtime, scanLatestMtimeBounded(sub))
            }
            return CacheDirProbe(hasNavmesh = hasNav, hasBlockTerrainInfo = hasBtid, latestMtimeMs = maxMtime)
        }

        private fun scanLatestMtimeBounded(dir: File): Long {
            var latest = dir.lastModified()
            val children = runCatching { dir.listFiles() }.getOrNull() ?: return latest
            var visited = 0
            for (child in children) {
                if (++visited > MAX_PROBE_ENTRIES) break
                latest = maxOf(latest, child.lastModified())
                if (child.isDirectory && child.name.startsWith("Uid_")) {
                    val grandChildren = runCatching { child.listFiles() }.getOrNull() ?: continue
                    var subVisited = 0
                    for (gc in grandChildren) {
                        if (++subVisited > MAX_PROBE_ENTRIES) break
                        latest = maxOf(latest, gc.lastModified())
                    }
                }
            }
            return latest
        }

        override fun isPackageInstalledFallback(packageName: String, userId: Int): Boolean {
            if (!isValidPackageName(packageName) || userId < 0) return false
            return runCatching {
                val pm = RemoteUtils.packageManager
                val cls = pm.javaClass
                val longMethod = runCatching {
                    cls.getMethod("getPackageInfo", String::class.java, Long::class.javaPrimitiveType, Int::class.javaPrimitiveType)
                }.getOrNull()
                if (longMethod != null) {
                    longMethod.invoke(pm, packageName, 0L, userId) != null
                } else {
                    val intMethod = cls.getMethod(
                        "getPackageInfo",
                        String::class.java,
                        Int::class.javaPrimitiveType,
                        Int::class.javaPrimitiveType,
                    )
                    intMethod.invoke(pm, packageName, 0, userId) != null
                }
            }.getOrDefault(false)
        }
    }

    /**
     * 在特权进程侧（Shizuku/Root）将游戏 `SceneCache/SceneUgcCache` 中最新的有效 UBLK 缓存
     * 原子同步到 `<piRoot>/overrides/blueprints/snapshots/live_ugc.ublk`，供应用侧 1:1 区域蓝图提取器
     * 在 Android 11+ Scoped Storage 下无障碍读取四层真值（高程/水域/路面/白线印花）。
     */
    fun syncLatestUblkSnapshot(cacheRoots: List<String>, piRoot: String): Boolean = runCatching {
        if (cacheRoots.isEmpty() || piRoot.isBlank()) return false
        var newest: File? = null
        var newestMtime = -1L
        for (root in cacheRoots) {
            val ugcDir = File(root, "SceneCache/SceneUgcCache")
            val files = runCatching { ugcDir.listFiles() }.getOrNull() ?: continue
            for (f in files) {
                if (!f.isFile || f.length() < 40L || f.length() > 64L * 1024L * 1024L) continue
                val magic = ByteArray(4)
                val okMagic = runCatching {
                    f.inputStream().use { it.read(magic) == 4 } &&
                        magic[0] == 'U'.code.toByte() && magic[1] == 'B'.code.toByte() &&
                        magic[2] == 'L'.code.toByte() && magic[3] == 'K'.code.toByte()
                }.getOrDefault(false)
                if (!okMagic) continue
                val mtime = f.lastModified()
                if (newest == null || mtime > newestMtime) {
                    newest = f
                    newestMtime = mtime
                }
            }
        }
        val src = newest ?: return false
        val dstDir = File(piRoot, "overrides/blueprints/snapshots")
        if (!dstDir.exists()) dstDir.mkdirs()
        dstDir.setReadable(true, false)
        dstDir.setExecutable(true, false)
        val dst = File(dstDir, "live_ugc.ublk")
        if (dst.isFile && dst.length() == src.length() && dst.lastModified() >= newestMtime) {
            dst.setReadable(true, false)
            return true
        }
        val tmp = File(dstDir, "live_ugc.ublk.tmp")
        src.inputStream().use { input ->
            tmp.outputStream().use { output -> input.copyTo(output) }
        }
        tmp.setReadable(true, false)
        tmp.setLastModified(newestMtime)
        if (dst.exists()) dst.delete()
        val ok = tmp.renameTo(dst)
        if (ok) {
            dst.setReadable(true, false)
            dst.setLastModified(newestMtime)
        } else {
            tmp.delete()
        }
        ok
    }.getOrDefault(false)
}
