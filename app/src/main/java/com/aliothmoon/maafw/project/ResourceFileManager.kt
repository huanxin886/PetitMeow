package com.aliothmoon.maafw.project

import com.aliothmoon.maafw.constant.AppFiles
import com.aliothmoon.maafw.constant.AppPaths
import com.aliothmoon.maafw.log.LogExportCollector
import io.github.huanxin886.petitmeow.core.crypto.toLowerHex
import io.github.huanxin886.petitmeow.core.storage.AtomicFileStore
import timber.log.Timber
import java.io.EOFException
import java.io.File
import java.io.IOException
import java.io.InputStream
import java.io.OutputStream
import java.security.MessageDigest
import java.util.concurrent.TimeUnit
import java.util.zip.CRC32
import java.util.zip.ZipException
import java.util.zip.ZipInputStream

/** 当前已安装 PI 资源的来源类型 */
enum class ResourceSource(val wire: String) {
    BUNDLED("bundled"),
    CUSTOM("custom"),
    NOT_INSTALLED("not_installed"),
}

/** 资源文件体检报告：精准反映内置清单 vs 磁盘现状、差异、废弃旧文件与临时残留 */
data class ResourceInspectionReport(
    val source: ResourceSource,
    val piRootPath: String,
    val bundledManifestSha256: String,
    val installedManifestSha256: String?,
    val customBaseManifestSha256: String?,
    val bundledFileCount: Int,
    val bundledTotalBytes: Long,
    val diskManagedFileCount: Int,
    val diskManagedTotalBytes: Long,
    val matchedFileCount: Int,
    val missingFiles: List<String>,
    val outdatedOrModifiedFiles: List<String>,
    val obsoleteFiles: List<String>,
    val staleTempEntries: List<String>,
    val hasBundledUpdateForCustom: Boolean,
    val protectedEntriesPresent: List<String>,
) {
    val isHealthyBundled: Boolean
        get() = source == ResourceSource.BUNDLED &&
            missingFiles.isEmpty() &&
            outdatedOrModifiedFiles.isEmpty() &&
            obsoleteFiles.isEmpty() &&
            staleTempEntries.isEmpty()

    val hasActionableIssues: Boolean
        get() = missingFiles.isNotEmpty() ||
            outdatedOrModifiedFiles.isNotEmpty() ||
            obsoleteFiles.isNotEmpty() ||
            staleTempEntries.isNotEmpty() ||
            hasBundledUpdateForCustom
}

/** 资源文件同步/补齐/清理动作的执行统计结果 */
data class ResourceOperationResult(
    val action: String,
    val sourceAfter: ResourceSource,
    val writtenFiles: Int,
    val skippedUnchangedFiles: Int,
    val deletedObsoleteFiles: Int,
    val deletedTempEntries: Int,
    val prunedEmptyDirs: Int,
    val prunedStaleLogs: Int,
    val freedBytes: Long,
    val bundledManifestSha256: String,
)

/**
 * 资源文件核心管理引擎：负责内置清单审计、文件级增量同步替换、自定义包缺失补齐与旧资源/临时残留自动清理。
 *
 * 红线不变量：
 * 1. `overrides/`（用户屏幕校准与模板覆写）在任何动作下都绝对禁止删除或覆盖；
 * 2. 非包受管的用户与运行数据目录（`debug/`、`config/`、`map/`、`cache/` 等）绝不被误判为废弃旧资源。
 */
class ResourceFileManager(
    private val pkg: PiPackage,
    private val versionCode: Int,
    private val logInclude: List<String> = emptyList(),
    private val now: () -> Long = System::currentTimeMillis,
    private val baseDirProvider: () -> File = { AppPaths.ROOT },
) {
    @Volatile
    private var cachedBundledManifest: PiManifest? = null

    /** 构建期 `pi-manifest.json` 存在时零成本缓存；无清单的单测包按需动态生成 */
    fun bundledManifest(): PiManifest {
        cachedBundledManifest?.let { return it }
        val built = PiManifest.buildFromPackage(pkg)
        cachedBundledManifest = built
        return built
    }

    /** 仅读取内置 `pi-manifest.json`（不触发 `openArchive()` 或 `open()` 扫描），不存在则返回 null */
    internal fun packagedManifestOrNull(): PiManifest? {
        cachedBundledManifest?.let { return it }
        val stream = pkg.openManifest() ?: return null
        val parsed = runCatching {
            stream.use { PiManifest.parseJson(it.bufferedReader(Charsets.UTF_8).readText()) }
        }.onFailure {
            Timber.w(it, "Failed to parse packaged pi-manifest.json")
        }.getOrNull()
        if (parsed != null) {
            cachedBundledManifest = parsed
        }
        return parsed
    }

    fun bundledManifestSha256OrNull(): String? =
        runCatching { bundledManifest().manifestSha256 }.getOrNull()

    /**
     * 精准检索内置清单 vs 磁盘 `<piRoot>` 与 `pi.installed_manifest.json`，返回完整结构化体检报告。
     * 阻塞 IO，调用方须在 IO 线程执行。
     */
    fun inspect(verifyHashes: Boolean = true): ResourceInspectionReport = synchronized(PiStorageLock) {
        val base = baseDirProvider()
        val piRoot = File(base, AppFiles.PI_DIR)
        val bundled = bundledManifest()
        val installed = PiManifest.readFileOrNull(File(base, PiManifest.INSTALLED_MANIFEST_NAME))
        val customBase = readTrimmedOrNull(File(base, PiManifest.CUSTOM_BASE_VERSION_NAME))
        val source = detectSource(base, piRoot)

        val missing = mutableListOf<String>()
        val outdated = mutableListOf<String>()
        var matched = 0
        var diskCount = 0
        var diskBytes = 0L

        for (entry in bundled.entries) {
            val file = File(piRoot, entry.path)
            if (!file.isFile) {
                missing += entry.path
                continue
            }
            val actualSize = file.length()
            diskCount++
            diskBytes += actualSize
            if (actualSize != entry.size) {
                outdated += entry.path
            } else if (verifyHashes) {
                val (_, actualSha) = PiManifest.sha256OfFile(file)
                if (actualSha != entry.sha256) {
                    outdated += entry.path
                } else {
                    matched++
                }
            } else {
                matched++
            }
        }

        val obsolete = collectObsoleteFiles(
            base = base,
            piRoot = piRoot,
            bundled = bundled,
            installed = installed,
            preserveCustomExtras = source == ResourceSource.CUSTOM && installed != null,
        )
        for (rel in obsolete) {
            val f = File(piRoot, rel)
            if (f.isFile) {
                diskCount++
                diskBytes += f.length()
            }
        }

        val staleTemps = findStaleTempEntries(base).map { it.name }.sorted()
        val protectedPresent = PiInstaller.PROTECTED_ROOT_ENTRIES
            .filter { File(piRoot, it).exists() }
            .sorted()

        val hasBundledUpdateForCustom = source == ResourceSource.CUSTOM &&
            bundled.entries.isNotEmpty() &&
            (customBase != bundled.manifestSha256 || missing.isNotEmpty())

        ResourceInspectionReport(
            source = source,
            piRootPath = piRoot.absolutePath,
            bundledManifestSha256 = bundled.manifestSha256,
            installedManifestSha256 = installed?.manifestSha256,
            customBaseManifestSha256 = customBase,
            bundledFileCount = bundled.entries.size,
            bundledTotalBytes = bundled.totalBytes,
            diskManagedFileCount = diskCount,
            diskManagedTotalBytes = diskBytes,
            matchedFileCount = matched,
            missingFiles = missing,
            outdatedOrModifiedFiles = outdated,
            obsoleteFiles = obsolete,
            staleTempEntries = staleTemps,
            hasBundledUpdateForCustom = hasBundledUpdateForCustom,
            protectedEntriesPresent = protectedPresent,
        )
    }

    /**
     * 以内置清单为准执行文件级同步替换：
     * - `forceAll = false`：仅提取缺失或 SHA-256 差异文件，未变更文件零重复写盘；
     * - `forceAll = true`：全量覆盖内置受管文件；
     * - 自动清理所有废弃旧资源文件、空父目录、临时残留与过期日志，切回/维持 `bundled`，绝不动 `overrides/`。
     */
    fun syncBundled(
        forceAll: Boolean = false,
        onProgress: PiUnpackProgress = NO_PROGRESS,
    ): ResourceOperationResult = synchronized(PiStorageLock) {
        val base = baseDirProvider()
        val piRoot = File(base, AppFiles.PI_DIR)
        base.mkdirs()
        piRoot.mkdirs()

        val bundled = bundledManifest()
        val installedBefore = PiManifest.readFileOrNull(File(base, PiManifest.INSTALLED_MANIFEST_NAME))

        val pathsToWrite = linkedSetOf<String>()
        var skippedUnchanged = 0
        for (entry in bundled.entries) {
            val file = File(piRoot, entry.path)
            if (forceAll || !file.isFile || file.length() != entry.size) {
                pathsToWrite += entry.path
            } else {
                val (_, actualSha) = PiManifest.sha256OfFile(file)
                if (actualSha != entry.sha256) {
                    pathsToWrite += entry.path
                } else {
                    skippedUnchanged++
                }
            }
        }

        val markerFile = File(base, PiInstaller.PI_MARKER_NAME)
        val sourceFile = File(base, PiInstaller.PI_SOURCE_NAME)
        val rootsFile = File(base, PiInstaller.PI_ROOTS_NAME)
        val installedManifestFile = File(base, PiManifest.INSTALLED_MANIFEST_NAME)
        val customBaseFile = File(base, PiManifest.CUSTOM_BASE_VERSION_NAME)

        // 若有待写条目，先使标记失效以维持掉电原子语义
        if (pathsToWrite.isNotEmpty() || !markerFile.isFile || readTrimmedOrNull(sourceFile) != PiInstaller.SOURCE_BUNDLED) {
            markerFile.delete()
            sourceFile.delete()
        }

        val writtenCount = if (pathsToWrite.isNotEmpty()) {
            extractSelectedEntries(
                dest = piRoot,
                selectedPaths = pathsToWrite,
                totalExpected = pathsToWrite.size,
                onProgress = onProgress,
            )
        } else {
            0
        }

        if (bundled.entries.isNotEmpty()) {
            requireInterfaceJson(piRoot)
        }

        // 同步到 bundled 时以 bundled 清单为唯一受管真相，彻底清理旧资源（含曾导入 custom 的冗余资源）
        val obsolete = collectObsoleteFiles(
            base = base,
            piRoot = piRoot,
            bundled = bundled,
            installed = installedBefore,
            preserveCustomExtras = false,
        )
        val (deletedObsolete, obsoleteFreed, prunedDirs) = deleteObsoleteAndPruneDirs(piRoot, obsolete)
        val (deletedTemps, tempFreed) = cleanStaleTempEntriesLocked(base)
        val (prunedLogs, logFreed) = pruneStaleLogsLocked(piRoot)

        ensureNoMedia(base)
        customBaseFile.delete()
        PiManifest.writeAtomically(installedManifestFile, bundled)
        writePiMetadataAtomically(rootsFile, bundled.rootEntries.joinToString("\n"))
        writePiMetadataAtomically(sourceFile, PiInstaller.SOURCE_BUNDLED)
        writePiMetadataAtomically(markerFile, bundledMarker())
        HotfixOverlayManager.retireIfSupersededByBundled(
            baseDir = base,
            currentBundledSha = bundled.manifestSha256,
            currentBundledVersion = HotfixOverlayManager.readBundledVersionFromPiRoot(piRoot),
        )

        ResourceOperationResult(
            action = ACTION_SYNC_BUNDLED,
            sourceAfter = ResourceSource.BUNDLED,
            writtenFiles = writtenCount,
            skippedUnchangedFiles = skippedUnchanged,
            deletedObsoleteFiles = deletedObsolete,
            deletedTempEntries = deletedTemps,
            prunedEmptyDirs = prunedDirs,
            prunedStaleLogs = prunedLogs,
            freedBytes = obsoleteFreed + tempFreed + logFreed,
            bundledManifestSha256 = bundled.manifestSha256,
        )
    }

    /**
     * 专为 `custom` 模式保留用户已修改文件：仅从内置包补齐磁盘缺失的文件，并清理临时残留与过期日志。
     */
    fun mergeBundledMissing(
        onProgress: PiUnpackProgress = NO_PROGRESS,
    ): ResourceOperationResult = synchronized(PiStorageLock) {
        val base = baseDirProvider()
        val piRoot = File(base, AppFiles.PI_DIR)
        base.mkdirs()
        piRoot.mkdirs()

        val bundled = bundledManifest()
        val sourceBefore = detectSource(base, piRoot)
        val installedBefore = PiManifest.readFileOrNull(File(base, PiManifest.INSTALLED_MANIFEST_NAME))

        val missingEntries = bundled.entries.filter { !File(piRoot, it.path).isFile }
        val missingPaths = missingEntries.mapTo(linkedSetOf()) { it.path }

        val writtenCount = if (missingPaths.isNotEmpty()) {
            extractSelectedEntries(
                dest = piRoot,
                selectedPaths = missingPaths,
                totalExpected = missingPaths.size,
                onProgress = onProgress,
            )
        } else {
            0
        }

        if (bundled.entries.isNotEmpty() && File(piRoot, INTERFACE_JSON).isFile) {
            ensureNoMedia(base)
        }

        val (deletedTemps, tempFreed) = cleanStaleTempEntriesLocked(base)
        val (prunedLogs, logFreed) = pruneStaleLogsLocked(piRoot)

        // 合并更新已安装清单与 roots，保持 custom 来源不变并刷新 custom_base_version
        val mergedEntries = linkedMapOf<String, PiManifestEntry>()
        installedBefore?.entries?.forEach { mergedEntries[it.path] = it }
        missingEntries.forEach { mergedEntries[it.path] = it }
        val mergedManifest = PiManifest.fromEntries(mergedEntries.values)
        PiManifest.writeAtomically(File(base, PiManifest.INSTALLED_MANIFEST_NAME), mergedManifest)

        val rootsFile = File(base, PiInstaller.PI_ROOTS_NAME)
        val existingRoots = readRoots(rootsFile).toMutableSet()
        missingEntries.forEach { existingRoots += it.path.substringBefore('/') }
        if (existingRoots.isNotEmpty()) {
            writePiMetadataAtomically(rootsFile, existingRoots.joinToString("\n"))
        }

        val sourceAfter = if (sourceBefore == ResourceSource.CUSTOM) {
            writePiMetadataAtomically(File(base, PiManifest.CUSTOM_BASE_VERSION_NAME), bundled.manifestSha256)
            ResourceSource.CUSTOM
        } else if (sourceBefore == ResourceSource.NOT_INSTALLED && File(piRoot, INTERFACE_JSON).isFile) {
            writePiMetadataAtomically(File(base, PiInstaller.PI_SOURCE_NAME), PiInstaller.SOURCE_BUNDLED)
            writePiMetadataAtomically(File(base, PiInstaller.PI_MARKER_NAME), bundledMarker())
            ResourceSource.BUNDLED
        } else {
            sourceBefore
        }

        ResourceOperationResult(
            action = ACTION_MERGE_MISSING,
            sourceAfter = sourceAfter,
            writtenFiles = writtenCount,
            skippedUnchangedFiles = bundled.entries.size - missingPaths.size,
            deletedObsoleteFiles = 0,
            deletedTempEntries = deletedTemps,
            prunedEmptyDirs = 0,
            prunedStaleLogs = prunedLogs,
            freedBytes = tempFreed + logFreed,
            bundledManifestSha256 = bundled.manifestSha256,
        )
    }

    /**
     * 自动清理 `obsoleteFiles` + `staleTempEntries` + 空目录 + 过期配方日志；绝不触碰 `overrides/` 与非受管用户目录。
     */
    fun cleanupObsolete(): ResourceOperationResult = synchronized(PiStorageLock) {
        val base = baseDirProvider()
        val piRoot = File(base, AppFiles.PI_DIR)
        val bundled = bundledManifest()
        val installed = PiManifest.readFileOrNull(File(base, PiManifest.INSTALLED_MANIFEST_NAME))
        val source = detectSource(base, piRoot)

        val obsolete = collectObsoleteFiles(
            base = base,
            piRoot = piRoot,
            bundled = bundled,
            installed = installed,
            preserveCustomExtras = source == ResourceSource.CUSTOM && installed != null,
        )
        val (deletedObsolete, obsoleteFreed, prunedDirs) = deleteObsoleteAndPruneDirs(piRoot, obsolete)
        val (deletedTemps, tempFreed) = cleanStaleTempEntriesLocked(base)
        val (prunedLogs, logFreed) = pruneStaleLogsLocked(piRoot)

        if (installed != null && deletedObsolete > 0) {
            val obsoleteSet = obsolete.toSet()
            val cleanedEntries = installed.entries.filterNot { it.path in obsoleteSet }
            PiManifest.writeAtomically(
                File(base, PiManifest.INSTALLED_MANIFEST_NAME),
                PiManifest.fromEntries(cleanedEntries),
            )
        }

        ResourceOperationResult(
            action = ACTION_CLEANUP_OBSOLETE,
            sourceAfter = source,
            writtenFiles = 0,
            skippedUnchangedFiles = 0,
            deletedObsoleteFiles = deletedObsolete,
            deletedTempEntries = deletedTemps,
            prunedEmptyDirs = prunedDirs,
            prunedStaleLogs = prunedLogs,
            freedBytes = obsoleteFreed + tempFreed + logFreed,
            bundledManifestSha256 = bundled.manifestSha256,
        )
    }

    /** 清理 `AppPaths.ROOT` 下遗留的 `pi.staging.*`、`pi.backup.*`、`pi.fingerprint` 等临时残留 */
    fun cleanStaleTempEntries(): Pair<Int, Long> = synchronized(PiStorageLock) {
        cleanStaleTempEntriesLocked(baseDirProvider())
    }

    /**
     * `PiInstaller.ensureInstalled()` 在 `pi.version` 匹配时的快速完整性与旧资源自检：
     * - 无缺失、无尺寸损坏、无废弃旧文件时直接快路径返回 `true`（零 `pkg.open()`）；
     * - 仅存在废弃旧文件时就地清理旧文件与空目录；
     * - 发现缺失或尺寸不一致时按内置清单精准提取修复。
     */
    internal fun verifyAndHealBundledFastPath(
        base: File,
        piRoot: File,
        onProgress: PiUnpackProgress,
    ): Boolean {
        val packaged = packagedManifestOrNull()
        val installed = PiManifest.readFileOrNull(File(base, PiManifest.INSTALLED_MANIFEST_NAME))
        val expected = packaged ?: installed ?: return true

        var needsExtract = false
        for (entry in expected.entries) {
            val f = File(piRoot, entry.path)
            if (!f.isFile || f.length() != entry.size) {
                needsExtract = true
                break
            }
        }

        val obsolete = collectObsoleteFiles(
            base = base,
            piRoot = piRoot,
            bundled = expected,
            installed = installed,
            preserveCustomExtras = false,
        )

        if (!needsExtract) {
            if (obsolete.isNotEmpty()) {
                deleteObsoleteAndPruneDirs(piRoot, obsolete)
            }
            if (packaged != null && (installed == null || obsolete.isNotEmpty())) {
                PiManifest.writeAtomically(File(base, PiManifest.INSTALLED_MANIFEST_NAME), packaged)
            }
            return true
        }

        // 发现缺失或尺寸受损：按内置清单精准提取缺失/变更条目并清旧
        syncBundled(forceAll = false, onProgress = onProgress)
        return true
    }

    internal fun bundledMarker(): String {
        val crc = pkg.archiveCrc()
        if (crc != null) return "$versionCode:$crc"
        val packagedSha = packagedManifestOrNull()?.manifestSha256?.take(16)
        return if (packagedSha != null) "$versionCode:m:$packagedSha" else versionCode.toString()
    }

    internal fun cleanStaleTempEntriesLocked(base: File): Pair<Int, Long> {
        val stale = findStaleTempEntries(base)
        var count = 0
        var freed = 0L
        for (entry in stale) {
            val size = entryByteSize(entry)
            if (entry.deleteRecursively()) {
                count++
                freed += size
            }
        }
        return count to freed
    }

    internal fun pruneStaleLogsLocked(piRoot: File): Pair<Int, Long> {
        if (logInclude.isEmpty() || !piRoot.isDirectory) return 0 to 0L
        val cutoff = now() - TimeUnit.DAYS.toMillis(LogExportCollector.ROLLING_KEEP_DAYS.toLong())
        var count = 0
        var freed = 0L
        LogExportCollector.piLogFiles(LogExportCollector.PiLogs(piRoot, logInclude))
            .filter { it.lastModified() < cutoff }
            .toList()
            .forEach { file ->
                val len = file.length()
                if (file.delete()) {
                    count++
                    freed += len
                }
            }
        return count to freed
    }

    internal fun collectObsoleteFiles(
        base: File,
        piRoot: File,
        bundled: PiManifest,
        installed: PiManifest?,
        preserveCustomExtras: Boolean,
    ): List<String> {
        if (!piRoot.isDirectory) return emptyList()
        val allowedPaths = if (preserveCustomExtras && installed != null) {
            bundled.entriesByPath.keys + installed.entriesByPath.keys
        } else {
            bundled.entriesByPath.keys
        }

        val candidates = linkedSetOf<String>()
        // 1. 曾登记在 pi.installed_manifest.json 中的历史受管文件
        installed?.entries?.forEach { entry ->
            if (entry.path.substringBefore('/') !in PiInstaller.PROTECTED_ROOT_ENTRIES) {
                if (File(piRoot, entry.path).isFile) {
                    candidates += entry.path
                }
            }
        }

        // 2. 内置/历史受管目录子树下的文件（如 resource/、resource_1080p/、以及曾由包声明的目录根）
        val rootsFromFile = readRoots(File(base, PiInstaller.PI_ROOTS_NAME))
        val managedDirs = linkedSetOf<String>()
        managedDirs += bundled.managedDirRoots
        installed?.managedDirRoots?.let { managedDirs += it }
        if (bundled.entries.isNotEmpty()) {
            managedDirs += KNOWN_RESOURCE_SUBTREES
        }
        for (rootName in rootsFromFile) {
            if (rootName in PiInstaller.PROTECTED_ROOT_ENTRIES) continue
            val child = File(piRoot, rootName)
            if (child.isDirectory) {
                managedDirs += rootName
            } else if (child.isFile) {
                candidates += rootName
            }
        }
        managedDirs -= PiInstaller.PROTECTED_ROOT_ENTRIES

        for (dirName in managedDirs) {
            val dir = File(piRoot, dirName)
            if (!dir.isDirectory) continue
            dir.walkTopDown().forEach { file ->
                if (!file.isFile) return@forEach
                val rel = file.relativeTo(piRoot).invariantSeparatorsPath
                if (rel.substringBefore('/') !in PiInstaller.PROTECTED_ROOT_ENTRIES) {
                    candidates += rel
                }
            }
        }

        return candidates
            .filter { path ->
                path !in allowedPaths && path.substringBefore('/') !in PiInstaller.PROTECTED_ROOT_ENTRIES
            }
            .sorted()
    }

    internal fun deleteObsoleteAndPruneDirs(piRoot: File, obsoletePaths: List<String>): Triple<Int, Long, Int> {
        if (obsoletePaths.isEmpty() || !piRoot.isDirectory) return Triple(0, 0L, 0)
        val piCanon = piRoot.canonicalFile
        var deletedCount = 0
        var freedBytes = 0L
        val parentDirs = linkedSetOf<File>()

        for (rel in obsoletePaths) {
            if (rel.substringBefore('/') in PiInstaller.PROTECTED_ROOT_ENTRIES) continue
            val file = runCatching { ZipSafety.resolveSafeTarget(piCanon, rel) }.getOrNull() ?: continue
            if (file.isFile) {
                val len = file.length()
                if (file.delete()) {
                    deletedCount++
                    freedBytes += len
                    file.parentFile?.let { parentDirs += it }
                }
            }
        }

        var prunedDirs = 0
        // 按深度从叶向根清理空目录，绝不删除 piRoot 本身与 overrides/
        val sortedDirs = parentDirs.sortedByDescending { it.path.length }
        for (start in sortedDirs) {
            var cursor: File? = start
            while (cursor != null && cursor != piCanon) {
                val relTop = cursor.relativeToOrNull(piCanon)?.invariantSeparatorsPath?.substringBefore('/')
                if (relTop == null || relTop in PiInstaller.PROTECTED_ROOT_ENTRIES) break
                val children = cursor.listFiles()
                if (children != null && children.isEmpty()) {
                    val parent = cursor.parentFile
                    if (cursor.delete()) {
                        prunedDirs++
                        cursor = parent
                        continue
                    }
                }
                break
            }
        }
        return Triple(deletedCount, freedBytes, prunedDirs)
    }

    private fun extractSelectedEntries(
        dest: File,
        selectedPaths: Set<String>,
        totalExpected: Int,
        onProgress: PiUnpackProgress,
    ): Int {
        val destCanon = dest.canonicalFile
        val buffer = ByteArray(COPY_BUFFER_BYTES)
        val archive = pkg.openArchive()
        var written = 0

        if (archive != null) {
            var current: String? = null
            try {
                ZipInputStream(archive).use { zip ->
                    while (true) {
                        current = null
                        val entry = zip.nextEntry ?: break
                        if (entry.isDirectory) {
                            zip.closeEntry()
                            continue
                        }
                        val name = normalizeZipName(entry.name)
                        current = name
                        val root = name.substringBefore('/')
                        if (root in PiInstaller.PROTECTED_ROOT_ENTRIES || name !in selectedPaths) {
                            zip.closeEntry()
                            continue
                        }
                        val outFile = File(dest, name)
                        val outCanon = outFile.canonicalFile
                        if (outCanon != destCanon && !outCanon.path.startsWith(destCanon.path + File.separator)) {
                            throw PiUnpackException("illegal PI archive entry: $name")
                        }
                        writeStreamAtomically(outFile, zip, buffer)
                        zip.closeEntry()
                        written++
                        onProgress(written, totalExpected, name)
                    }
                }
            } catch (e: ZipException) {
                throw archiveFailure(current, written, e)
            } catch (e: EOFException) {
                throw archiveFailure(current, written, e)
            }
            return written
        }

        for (path in selectedPaths) {
            if (path.substringBefore('/') in PiInstaller.PROTECTED_ROOT_ENTRIES) continue
            val outFile = ZipSafety.resolveSafeTarget(destCanon, path)
            pkg.open(path).use { input ->
                writeStreamAtomically(outFile, input, buffer)
            }
            written++
            onProgress(written, totalExpected, path)
        }
        return written
    }

    private fun writeStreamAtomically(outFile: File, input: InputStream, buffer: ByteArray) {
        val res = AtomicFileStore.writeStreamAtomic(
            target = outFile,
            maintainBackup = false,
            allowEmpty = true,
        ) { out ->
            copyWithBuffer(input, out, buffer)
            true
        }
        if (!res.ok) {
            when (val cause = res.cause) {
                is IOException -> throw cause
                is RuntimeException -> throw cause
                else -> throw IOException(res.errorMessage ?: "Failed to write ${outFile.name}", cause)
            }
        }
    }

    private fun archiveFailure(entry: String?, done: Int, cause: IOException): PiArchiveException =
        PiArchiveException(entry ?: "entry header", done, isArchiveCorrupt(), cause)

    private fun isArchiveCorrupt(): Boolean {
        val expected = pkg.archiveCrc() ?: return false
        val actual = try {
            pkg.openArchive()?.use(::crc32Of) ?: return false
        } catch (e: IOException) {
            Timber.w(e, "Cannot checksum the PI archive")
            return false
        }
        return actual != expected
    }

    private fun crc32Of(input: InputStream): Long {
        val crc = CRC32()
        val buffer = ByteArray(COPY_BUFFER_BYTES)
        while (true) {
            val read = input.read(buffer)
            if (read <= 0) break
            crc.update(buffer, 0, read)
        }
        return crc.value
    }

    private fun normalizeZipName(raw: String): String {
        val name = raw.replace('\\', '/').trimStart('/')
        if (name.isEmpty() || name.split('/').any { it == ".." }) {
            throw PiUnpackException("illegal PI archive entry: $raw")
        }
        return name
    }

    private fun requireInterfaceJson(dest: File) {
        if (!File(dest, INTERFACE_JSON).isFile) {
            throw PiUnpackException("PI archive is missing $INTERFACE_JSON")
        }
    }

    private fun ensureNoMedia(base: File) {
        val noMedia = File(base, NO_MEDIA_NAME)
        if (!noMedia.exists()) {
            runCatching { noMedia.createNewFile() }
        }
    }

    private fun copyWithBuffer(input: InputStream, output: OutputStream, buffer: ByteArray) {
        while (true) {
            val read = input.read(buffer)
            if (read <= 0) break
            output.write(buffer, 0, read)
        }
    }

    companion object {
        const val ACTION_SYNC_BUNDLED = "sync_bundled"
        const val ACTION_MERGE_MISSING = "merge_missing"
        const val ACTION_CLEANUP_OBSOLETE = "cleanup_obsolete"

        private val KNOWN_RESOURCE_SUBTREES: Set<String> = setOf("resource", "resource_1080p")

        private const val INTERFACE_JSON = "interface.json"
        private const val NO_MEDIA_NAME = ".nomedia"
        private const val COPY_BUFFER_BYTES = 128 * 1024
        private val NO_PROGRESS: PiUnpackProgress = { _, _, _ -> }

        internal fun detectSource(base: File, piRoot: File): ResourceSource {
            if (!piRoot.isDirectory) return ResourceSource.NOT_INSTALLED
            val src = readTrimmedOrNull(File(base, PiInstaller.PI_SOURCE_NAME))
            return when {
                src == PiInstaller.SOURCE_CUSTOM -> ResourceSource.CUSTOM
                src == PiInstaller.SOURCE_BUNDLED -> ResourceSource.BUNDLED
                File(base, PiInstaller.PI_MARKER_NAME).isFile -> ResourceSource.BUNDLED
                else -> ResourceSource.NOT_INSTALLED
            }
        }

        internal fun findStaleTempEntries(base: File): List<File> {
            if (!base.isDirectory) return emptyList()
            return base.listFiles().orEmpty().filter { child ->
                val name = child.name
                name.startsWith("pi.staging.") ||
                    name.startsWith("pi.backup.") ||
                    name.startsWith("pi.hotfix.staging.") ||
                    name.startsWith("pi.hotfix.backup.") ||
                    name.startsWith("pi.hotfix.retire.") ||
                    name.startsWith("pi.model-hotfix.staging.") ||
                    name.startsWith("pi.model-hotfix.backup.") ||
                    name.startsWith("pi.model-hotfix.retire.") ||
                    name == LEGACY_FINGERPRINT_NAME ||
                    (name.startsWith("pi.") && name.endsWith(".tmp"))
            }
        }

        internal fun readRoots(rootsFile: File): List<String> {
            if (!rootsFile.isFile) return emptyList()
            return rootsFile.readLines(Charsets.UTF_8)
                .map(String::trim)
                .filter { it.isNotEmpty() && it != "." && it != ".." && '/' !in it && '\\' !in it }
        }

        internal fun readTrimmedOrNull(file: File): String? =
            if (file.isFile) runCatching { file.readText(Charsets.UTF_8).trim() }.getOrNull()?.takeIf(String::isNotEmpty) else null

        internal fun entryByteSize(entry: File): Long = when {
            entry.isFile -> entry.length()
            entry.isDirectory -> entry.walkTopDown().filter { it.isFile }.sumOf { it.length() }
            else -> 0L
        }

        private const val LEGACY_FINGERPRINT_NAME = "pi.fingerprint"
    }
}

/** 单遍流式复制同时计算大小与 SHA-256，供无清单单测包免二次打开 */
internal fun copyAndDigest(input: InputStream, output: OutputStream, buffer: ByteArray): Pair<Long, String> {
    val digest = MessageDigest.getInstance("SHA-256")
    var total = 0L
    while (true) {
        val read = input.read(buffer)
        if (read <= 0) break
        digest.update(buffer, 0, read)
        output.write(buffer, 0, read)
        total += read
    }
    return total to digest.digest().toLowerHex()
}
