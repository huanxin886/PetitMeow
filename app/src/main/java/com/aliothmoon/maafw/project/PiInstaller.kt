package com.aliothmoon.maafw.project

import android.content.Context
import com.aliothmoon.maafw.constant.AppFiles
import com.aliothmoon.maafw.constant.AppPaths
import io.github.huanxin886.petitmeow.core.crypto.toLowerHex
import timber.log.Timber
import java.io.ByteArrayOutputStream
import java.io.EOFException
import java.io.File
import java.io.FileNotFoundException
import java.io.IOException
import java.io.InputStream
import java.security.MessageDigest
import java.util.concurrent.atomic.AtomicInteger
import java.util.zip.CRC32
import java.util.zip.ZipException
import java.util.zip.ZipFile
import java.util.zip.ZipInputStream

/**
 * 打包进 APK 的 PI 只读包
 * 不复用 ProjectSource：解包要按字节搬运图片与模型，read(String) 的文本语义不够用
 */
interface PiPackage {
    /** 无归档时按这条逐个 [open]；生产走 [openArchive]，清单不参与解包 */
    fun manifest(): List<String>

    fun open(path: String): InputStream

    /** PI 归档；解包按 zip 顺序扫一遍。单测内存包没有这份 */
    fun openArchive(): InputStream? = null

    /** 出包时记下的整份归档 CRC；解包出错时拿它判是不是包本身坏了，拿不到就是 null */
    fun archiveCrc(): Long? = null

    /** 构建期随 `pi.zip` 同目录生成的确定性文件清单（`assets/pi-manifest.json`）；无清单时返回 null */
    fun openManifest(): InputStream? = null
}

/** zip-slip / 缺根文件：解包失败，由 [PiInstallCoordinator] 收成 Failed */
class PiUnpackException(message: String) : IOException(message)

/**
 * 读归档时 inflate 出错
 * [corrupt] 为 true 是重读整份归档、确认 CRC 与 [PiPackage.archiveCrc] 不符：包本身坏了，重解多少次都一样
 */
class PiArchiveException(entry: String, done: Int, val corrupt: Boolean, cause: IOException) : IOException(
    "${if (corrupt) "corrupt PI archive" else "cannot inflate PI archive"} at $entry " +
        "(after $done entries): ${cause.message}",
    cause,
)

/** [PiInstaller.installedDir] 在标记未提交时抛；不解包 */
class PiNotInstalledException(dir: File) : IllegalStateException("PI is not installed: ${dir.absolutePath}")

/** 路径一律相对 PI 根，与 [ProjectSource] 保持同一套相对路径语义 */
class AssetPiPackage(context: Context) : PiPackage {

    private val assets = context.applicationContext.assets
    private val apkPath = context.applicationContext.applicationInfo.sourceDir

    override fun manifest(): List<String> = emptyList()

    override fun open(path: String): InputStream = throw FileNotFoundException(path)

    override fun openArchive(): InputStream? = try {
        assets.open(PI_ARCHIVE_ASSET)
    } catch (_: FileNotFoundException) {
        null
    }

    override fun openManifest(): InputStream? = try {
        assets.open(PiManifest.PI_MANIFEST_ASSET)
    } catch (_: FileNotFoundException) {
        null
    }

    // AssetManager 读 STORED 条目不校验 CRC；签名校验被关掉的机器上，下载残缺的 APK 照样装得上，只剩中央目录这份可对
    override fun archiveCrc(): Long? = try {
        ZipFile(apkPath).use { apk -> apk.getEntry("assets/$PI_ARCHIVE_ASSET")?.crc?.takeIf { it >= 0 } }
    } catch (e: IOException) {
        Timber.w(e, "Cannot read the PI archive CRC from %s", apkPath)
        null
    }
}

/**
 * 逐条目的解包进度；done 从 1 起计
 * 归档扫 zip 且无内置清单时不知道总数，[total] 为 0；有清单或单测内存包时 [total] 为待写条数
 */
typealias PiUnpackProgress = (done: Int, total: Int, path: String) -> Unit

/**
 * 把打包的 PI 解包并维护到应用外部私有目录
 * native MaaFramework 只认文件系统路径，而 APK 内的 assets 条目不是文件；落点不能用 filesDir——
 * 特权进程是 shell 身份，进不去 0700 的 app 私有目录（docs/privileged-runtime.md §9）
 *
 * 启动自动治理策略（A1）：
 * - 总是先清理 `AppPaths.ROOT` 下遗留的 `pi.staging.*` / `pi.backup.*` / 旧 `pi.fingerprint`；
 * - `custom` 模式绝不静默覆盖用户热导入包，仅清临时残留，由 [resourceManager] 暴露更新提示；
 * - `bundled` 模式标记一致时快速校验完整性与废弃旧资源，按需精准提取替换并清理旧资源与空目录；
 * - `bundled` 模式版本/内容变更时执行文件级增量同步，未变文件免重复写盘，废弃旧文件与空父目录自动清零。
 */
class PiInstaller(
    private val pkg: PiPackage,
    private val versionCode: Int,
    /** 配方的 `logs.include`，相对 PI 根的 glob；升级与清理时按它清掉过期的 agent 日志 */
    private val logInclude: List<String> = emptyList(),
    private val now: () -> Long = System::currentTimeMillis,
) {
    /** 共享同一份 [PiPackage] 与版本上下文的资源文件管理引擎 */
    val resourceManager: ResourceFileManager = ResourceFileManager(
        pkg = pkg,
        versionCode = versionCode,
        logInclude = logInclude,
        now = now,
    )

    // Local APK builds can replace bundled models without advancing the Git-derived versionCode.
    private val bundledMarker: String by lazy { resourceManager.bundledMarker() }

    /**
     * 已解包的 PI 根目录，本身不解包
     * 就绪定义与 [ensureInstalled] 相同，内置包要求标记匹配。
     */
    fun installedDir(): File {
        val target = File(AppPaths.ROOT, AppFiles.PI_DIR)
        if (!isCurrentInstall(AppPaths.ROOT, target)) {
            throw PiNotInstalledException(target)
        }
        return target
    }

    /**
     * 内置包标记匹配时快速校验完整性与旧资源并复用，否则按文件级增量同步并保留包外用户目录。
     * 阻塞 IO：调用方须在 IO 线程
     */
    fun ensureInstalled(onProgress: PiUnpackProgress = NO_PROGRESS): File = synchronized(PiStorageLock) {
        val base = AppPaths.ROOT
        val target = File(base, AppFiles.PI_DIR)
        // 启动阶段始终清理残留临时目录与旧指纹标记
        resourceManager.cleanStaleTempEntriesLocked(base)
        if (isCurrentInstall(base, target)) {
            if (isCustomSource(base)) {
                return target
            }
            resourceManager.verifyAndHealBundledFastPath(base, target, onProgress)
            return target
        }
        return install(base, onProgress, wipe = false)
    }

    /**
     * 不看标记，无条件重解；设置页的手动重来与失败重试都走这条
     *
     * 眼下这份是完整的才全清：那是用户点「重新解压」要的恢复原样，agent 写坏的记录也靠它清（严格保留 overrides/）。
     * 标记对不上说明上一次重解没走完，这时的重试是那次升级的延续，agent 数据照样留着
     */
    fun reinstall(onProgress: PiUnpackProgress = NO_PROGRESS): File = synchronized(PiStorageLock) {
        val base = AppPaths.ROOT
        resourceManager.cleanStaleTempEntriesLocked(base)
        return install(base, onProgress, wipe = isCurrentInstall(base, File(base, AppFiles.PI_DIR)))
    }

    /** 当前安装是否来自用户热导入的自定义资源包（`pi.source=custom`） */
    fun isCustomSource(): Boolean = isCustomSource(AppPaths.ROOT)

    private fun isCustomSource(base: File): Boolean {
        val sourceFile = File(base, PI_SOURCE_NAME)
        return sourceFile.isFile && sourceFile.readText(Charsets.UTF_8).trim() == SOURCE_CUSTOM
    }

    private fun isCurrentInstall(base: File, target: File): Boolean {
        if (!target.isDirectory) return false
        // 用户热导入的自定义资源包不随 APK versionCode 变动被内置包静默覆盖
        if (isCustomSource(base)) {
            return File(target, INTERFACE_JSON).isFile
        }
        val marker = File(base, PI_MARKER_NAME)
        return marker.isFile && marker.readText(Charsets.UTF_8).trim() == bundledMarker
    }

    private fun install(base: File, onProgress: PiUnpackProgress, wipe: Boolean): File {
        val target = File(base, AppFiles.PI_DIR)
        // 有构建期清单且非全清恢复时，直接走文件级增量同步（SHA-256 一致零写盘 + 自动清旧）
        if (!wipe && resourceManager.packagedManifestOrNull() != null) {
            resourceManager.syncBundled(forceAll = false, onProgress = onProgress)
            return target
        }

        val marker = File(base, PI_MARKER_NAME)
        val rootsFile = File(base, PI_ROOTS_NAME)
        val sourceFile = File(base, PI_SOURCE_NAME)
        val installedManifestFile = File(base, PiManifest.INSTALLED_MANIFEST_NAME)
        val customBaseFile = File(base, PiManifest.CUSTOM_BASE_VERSION_NAME)

        val previousInstalled = if (!wipe) PiManifest.readFileOrNull(installedManifestFile) else null
        val previousRoots = if (!wipe) ResourceFileManager.readRoots(rootsFile) else emptyList()

        // 顺序不能换：标记先失效，解包中途掉电时残留内容不会被当成完整的一份
        marker.delete()
        sourceFile.delete()
        customBaseFile.delete()
        resourceManager.cleanStaleTempEntriesLocked(base)

        if (wipe) {
            // 严格保护用户本地校准与模板覆写目录 overrides/，reinstall 恢复内置包时绝不清空它
            deleteUnprotectedChildren(target)
        }
        target.mkdirs()

        val result = unpack(target, onProgress, skipUnchanged = !wipe)
        val newManifest = PiManifest.fromEntries(result.entries)

        if (!wipe) {
            val obsolete = resourceManager.collectObsoleteFiles(
                base = base,
                piRoot = target,
                bundled = newManifest,
                installed = previousInstalled,
                preserveCustomExtras = false,
            )
            resourceManager.deleteObsoleteAndPruneDirs(target, obsolete)
            // 清理上一版存在、新版已彻底移除且不含文件的空顶层受管目录
            previousRoots
                .filterNot { it in newManifest.rootEntries || it in PROTECTED_ROOT_ENTRIES }
                .forEach { oldRoot ->
                    val oldFile = File(target, oldRoot)
                    if (oldFile.exists()) {
                        oldFile.deleteRecursively()
                    }
                }
            resourceManager.pruneStaleLogsLocked(target)
        }

        ensureNoMedia(base)
        PiManifest.writeAtomically(installedManifestFile, newManifest)
        writePiMetadataAtomically(rootsFile, result.roots.joinToString("\n"))
        writePiMetadataAtomically(sourceFile, SOURCE_BUNDLED)
        writePiMetadataAtomically(marker, bundledMarker)
        HotfixOverlayManager.retireIfSupersededByBundled(
            baseDir = base,
            currentBundledSha = newManifest.manifestSha256,
            currentBundledVersion = HotfixOverlayManager.readBundledVersionFromPiRoot(target),
        )
        return target
    }

    private fun deleteUnprotectedChildren(target: File) {
        if (!target.isDirectory) return
        target.listFiles()?.forEach { child ->
            if (child.name !in PROTECTED_ROOT_ENTRIES) {
                child.deleteRecursively()
            }
        }
    }

    private data class UnpackResult(
        val roots: Set<String>,
        val entries: List<PiManifestEntry>,
    )

    /** 单遍流式解包并同步记录每条目的 `(size, sha256)`，兼顾单测 `openCount` 与增量免重写 */
    private fun unpack(
        dest: File,
        onProgress: PiUnpackProgress,
        skipUnchanged: Boolean,
    ): UnpackResult {
        val archive = pkg.openArchive()
        if (archive != null) {
            return ZipInputStream(archive).use { zip -> unpackZip(dest, zip, onProgress, skipUnchanged) }
        }

        val entries = pkg.manifest().filterNot { rootOf(it) in PROTECTED_ROOT_ENTRIES }
        if (entries.isEmpty()) return UnpackResult(emptySet(), emptyList())
        val roots = entries.mapTo(linkedSetOf(), ::rootOf)
        entries.mapNotNullTo(mutableSetOf()) { File(dest, it).parentFile }.forEach { it.mkdirs() }
        val buffer = ByteArray(COPY_BUFFER_BYTES)
        val done = AtomicInteger()
        val manifestEntries = ArrayList<PiManifestEntry>(entries.size)
        for (entry in entries) {
            val outFile = File(dest, entry)
            val (size, sha) = pkg.open(entry).use { input ->
                writeEntryIfChanged(outFile, input, buffer, skipUnchanged)
            }
            manifestEntries += PiManifestEntry(path = entry, size = size, sha256 = sha)
            onProgress(done.incrementAndGet(), entries.size, entry)
        }
        requireInterfaceJson(dest)
        return UnpackResult(roots, manifestEntries)
    }

    private fun unpackZip(
        dest: File,
        zip: ZipInputStream,
        onProgress: PiUnpackProgress,
        skipUnchanged: Boolean,
    ): UnpackResult {
        val destCanon = dest.canonicalFile
        val buffer = ByteArray(COPY_BUFFER_BYTES)
        val roots = linkedSetOf<String>()
        val manifestEntries = mutableListOf<PiManifestEntry>()
        var done = 0
        // 读条目头时出错则为 null
        var current: String? = null
        try {
            while (true) {
                current = null
                val zipEntry = zip.nextEntry ?: break
                if (zipEntry.isDirectory) {
                    zip.closeEntry()
                    continue
                }
                val name = normalizeZipName(zipEntry.name)
                current = name
                val outFile = File(dest, name)
                val outCanon = outFile.canonicalFile
                if (outCanon != destCanon && !outCanon.path.startsWith(destCanon.path + File.separator)) {
                    throw PiUnpackException("illegal PI archive entry: $name")
                }
                val root = rootOf(name)
                if (root in PROTECTED_ROOT_ENTRIES) {
                    zip.closeEntry()
                    continue
                }
                roots.add(root)
                outFile.parentFile?.mkdirs()
                val (size, sha) = writeEntryIfChanged(outFile, zip, buffer, skipUnchanged)
                manifestEntries += PiManifestEntry(path = name, size = size, sha256 = sha)
                zip.closeEntry()
                done++
                onProgress(done, 0, name)
            }
        } catch (e: ZipException) {
            throw archiveFailure(current, done, e)
        } catch (e: EOFException) {
            throw archiveFailure(current, done, e)
        }
        if (done > 0) requireInterfaceJson(dest)
        return UnpackResult(roots, manifestEntries)
    }

    /**
     * 增量升级且目标文件已存在时，比对内容 SHA-256 一致则跳过磁盘写入，避免无谓覆写；
     * 否则单遍流式写出并顺带算出 `(size, sha256)`。
     */
    private fun writeEntryIfChanged(
        outFile: File,
        input: InputStream,
        buffer: ByteArray,
        skipUnchanged: Boolean,
    ): Pair<Long, String> {
        if (!skipUnchanged || !outFile.isFile) {
            return outFile.outputStream().use { output -> copyAndDigest(input, output, buffer) }
        }

        val digest = MessageDigest.getInstance("SHA-256")
        val memBuf = ByteArrayOutputStream()
        var spilledTmp: File? = null
        var spilledOut: java.io.OutputStream? = null
        var total = 0L

        try {
            while (true) {
                val read = input.read(buffer)
                if (read <= 0) break
                digest.update(buffer, 0, read)
                total += read
                if (spilledOut == null && total <= IN_MEMORY_DIFF_LIMIT_BYTES) {
                    memBuf.write(buffer, 0, read)
                } else {
                    if (spilledOut == null) {
                        val tmp = File(outFile.parentFile, ".${outFile.name}.upgrade.tmp")
                        spilledTmp = tmp
                        val fos = tmp.outputStream()
                        spilledOut = fos
                        memBuf.writeTo(fos)
                        memBuf.reset()
                    }
                    spilledOut.write(buffer, 0, read)
                }
            }
            spilledOut?.close()
            spilledOut = null

            val incomingSha = digest.digest().toLowerHex()
            val unchanged = outFile.length() == total && PiManifest.sha256OfFile(outFile).second == incomingSha
            if (unchanged) {
                spilledTmp?.delete()
                return total to incomingSha
            }

            if (spilledTmp != null) {
                if (!spilledTmp.renameTo(outFile)) {
                    outFile.delete()
                    if (!spilledTmp.renameTo(outFile)) {
                        spilledTmp.copyTo(outFile, overwrite = true)
                        spilledTmp.delete()
                    }
                }
            } else {
                outFile.outputStream().use { out -> memBuf.writeTo(out) }
            }
            return total to incomingSha
        } catch (t: Throwable) {
            runCatching { spilledOut?.close() }
            spilledTmp?.delete()
            throw t
        }
    }

    /** inflate 出错分不清是包坏了还是这一遍没读对，只能把整份归档重读一遍对 CRC；正常解包不多读这一遍 */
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

    private fun rootOf(entry: String): String = entry.substringBefore('/')

    private fun requireInterfaceJson(dest: File) {
        if (!File(dest, INTERFACE_JSON).isFile) {
            throw PiUnpackException("PI archive is missing $INTERFACE_JSON")
        }
    }

    private fun normalizeZipName(raw: String): String {
        val name = raw.replace('\\', '/').trimStart('/')
        if (name.isEmpty() || name.split('/').any { it == ".." }) {
            throw PiUnpackException("illegal PI archive entry: $raw")
        }
        return name
    }

    /** 外部私有目录会被媒体扫描，PI 里的 PNG 会整片进相册 */
    private fun ensureNoMedia(base: File) {
        val noMedia = File(base, NO_MEDIA_NAME)
        if (!noMedia.exists()) {
            runCatching { noMedia.createNewFile() }
        }
    }

    companion object {
        /** 解包全部成功后才提交安装标记。 */
        const val PI_MARKER_NAME = "pi.version"

        /** 上一次解包带来的根级条目名，一行一个；下次重解靠它认出哪些是包的、哪些是 agent 写的 */
        const val PI_ROOTS_NAME = "pi.roots"

        /** 安装来源标记：`bundled`（内置）或 `custom`（用户热导入） */
        const val PI_SOURCE_NAME = "pi.source"
        const val SOURCE_BUNDLED = "bundled"
        const val SOURCE_CUSTOM = "custom"

        /** 独立轻量热更叠加层目录名（`<piRoot>/hotfix/`） */
        const val HOTFIX_DIR_NAME = HotfixConstants.HOTFIX_DIR_NAME

        /** 独立 ONNX 模型热更叠加层目录名（`<piRoot>/model-hotfix/`） */
        const val MODEL_HOTFIX_DIR_NAME = ModelHotfixConstants.MODEL_HOTFIX_DIR_NAME

        /** reinstall、增量同步与热替换期间严格保护的根级目录与关键本地文件（含 `overrides/`、`hotfix/`、`model-hotfix/` 与 `account_salt.bin`）。 */
        val PROTECTED_ROOT_ENTRIES: Set<String> =
            io.github.huanxin886.petitmeow.core.storage.AppStorageRegistry.PROTECTED_PI_ROOT_ENTRIES +
                HOTFIX_DIR_NAME +
                MODEL_HOTFIX_DIR_NAME

        private const val INTERFACE_JSON = "interface.json"
        private const val NO_MEDIA_NAME = ".nomedia"
        private const val COPY_BUFFER_BYTES = 128 * 1024
        private const val IN_MEMORY_DIFF_LIMIT_BYTES = 2L * 1024L * 1024L

        private val NO_PROGRESS: PiUnpackProgress = { _, _, _ -> }
    }
}

/** 构建期 packPiArchive 落在 assets 根的 PI 归档；散装 assets 会被 AAPT 改写 */
internal const val PI_ARCHIVE_ASSET = "pi.zip"
