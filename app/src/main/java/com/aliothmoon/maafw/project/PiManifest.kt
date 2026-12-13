package com.aliothmoon.maafw.project

import kotlinx.serialization.json.Json
import kotlinx.serialization.json.JsonArray
import kotlinx.serialization.json.JsonObject
import kotlinx.serialization.json.buildJsonArray
import kotlinx.serialization.json.buildJsonObject
import kotlinx.serialization.json.contentOrNull
import kotlinx.serialization.json.intOrNull
import kotlinx.serialization.json.jsonObject
import kotlinx.serialization.json.jsonPrimitive
import kotlinx.serialization.json.longOrNull
import kotlinx.serialization.json.put
import timber.log.Timber
import java.io.File
import java.io.IOException
import java.io.InputStream
import java.security.MessageDigest
import java.util.zip.ZipInputStream

/** 单个受管 PI 文件的确定性元数据条目 */
data class PiManifestEntry(
    val path: String,
    val size: Long,
    val sha256: String,
)

/**
 * PI 资源文件清单（构建期 `assets/pi-manifest.json` 与运行期 `pi.installed_manifest.json` 共用）。
 *
 * 条目严格按 `path` ASCII 升序排列且不含时间戳，确保构建缓存命中与跨端哈希一致。
 */
data class PiManifest(
    val schemaVersion: Int = CURRENT_SCHEMA_VERSION,
    val manifestSha256: String,
    val entries: List<PiManifestEntry>,
) {
    val entriesByPath: Map<String, PiManifestEntry> by lazy {
        entries.associateBy { it.path }
    }

    val totalBytes: Long by lazy {
        entries.sumOf { it.size }
    }

    val rootEntries: Set<String> by lazy {
        entries.mapTo(linkedSetOf()) { it.path.substringBefore('/') }
    }

    /** 清单中包含的顶层目录根（如 `resource`、`resource_1080p`），不含顶层单文件 */
    val managedDirRoots: Set<String> by lazy {
        entries.mapNotNullTo(linkedSetOf()) { entry ->
            val slash = entry.path.indexOf('/')
            if (slash > 0) entry.path.substring(0, slash) else null
        }
    }

    companion object {
        const val CURRENT_SCHEMA_VERSION = 1

        /** 构建期随 `pi.zip` 注入 assets 根的确定性内置文件清单 */
        const val PI_MANIFEST_ASSET = "pi-manifest.json"

        /** 每次安装/同步/热导入成功后落盘于 `AppPaths.ROOT` 的受管文件清单 */
        const val INSTALLED_MANIFEST_NAME = "pi.installed_manifest.json"

        /** 用户热导入自定义资源包时记录的当前 APK 内置清单 SHA-256，用于检测新版内置资源更新 */
        const val CUSTOM_BASE_VERSION_NAME = "pi.custom_base_version"

        private const val HASH_BUFFER_BYTES = 64 * 1024

        private val parserJson = Json { ignoreUnknownKeys = true }

        /** 与 build-logic `buildPiManifestFromZip` 逐字节一致的清单指纹算法 */
        fun computeManifestSha256(sortedEntries: List<PiManifestEntry>): String {
            val digest = MessageDigest.getInstance("SHA-256")
            for (entry in sortedEntries) {
                digest.update("${entry.path}\t${entry.size}\t${entry.sha256}\n".toByteArray(Charsets.UTF_8))
            }
            return digest.digest().toLowerHex()
        }

        /** 归一化路径、过滤受保护根条目、按 path ASCII 升序去重并派生确定性 `manifestSha256` */
        fun fromEntries(entries: Collection<PiManifestEntry>): PiManifest {
            val dedup = linkedMapOf<String, PiManifestEntry>()
            for (raw in entries) {
                val normalized = ZipSafety.sanitizeEntryName(raw.path)
                if (normalized.substringBefore('/') in PiInstaller.PROTECTED_ROOT_ENTRIES) continue
                dedup[normalized] = PiManifestEntry(
                    path = normalized,
                    size = raw.size.coerceAtLeast(0L),
                    sha256 = raw.sha256.lowercase(),
                )
            }
            val sorted = dedup.values.sortedWith(compareBy { it.path })
            return PiManifest(
                schemaVersion = CURRENT_SCHEMA_VERSION,
                manifestSha256 = computeManifestSha256(sorted),
                entries = sorted,
            )
        }

        fun toJson(manifest: PiManifest): String =
            buildJsonObject {
                put("schemaVersion", manifest.schemaVersion)
                put("manifestSha256", manifest.manifestSha256)
                put(
                    "entries",
                    buildJsonArray {
                        for (entry in manifest.entries) {
                            add(
                                buildJsonObject {
                                    put("path", entry.path)
                                    put("size", entry.size)
                                    put("sha256", entry.sha256)
                                },
                            )
                        }
                    },
                )
            }.toString()

        fun parseJson(raw: String): PiManifest {
            val root = parserJson.parseToJsonElement(raw).jsonObject
            val schemaVersion = root["schemaVersion"]?.jsonPrimitive?.intOrNull ?: CURRENT_SCHEMA_VERSION
            require(schemaVersion >= 1) { "Unsupported PI manifest schemaVersion: $schemaVersion" }
            val rawEntries = (root["entries"] as? JsonArray).orEmpty()
            val parsed = ArrayList<PiManifestEntry>(rawEntries.size)
            for (el in rawEntries) {
                val obj = el as? JsonObject ?: continue
                val rawPath = obj["path"]?.jsonPrimitive?.contentOrNull?.takeIf(String::isNotBlank) ?: continue
                val size = obj["size"]?.jsonPrimitive?.longOrNull ?: continue
                val sha = obj["sha256"]?.jsonPrimitive?.contentOrNull?.takeIf(String::isNotBlank) ?: continue
                val cleanPath = ZipSafety.sanitizeEntryName(rawPath)
                if (cleanPath.substringBefore('/') in PiInstaller.PROTECTED_ROOT_ENTRIES) continue
                parsed += PiManifestEntry(path = cleanPath, size = size.coerceAtLeast(0L), sha256 = sha.lowercase())
            }
            val sorted = parsed.associateBy { it.path }.values.sortedWith(compareBy { it.path })
            val computedSha = computeManifestSha256(sorted)
            return PiManifest(
                schemaVersion = schemaVersion,
                manifestSha256 = computedSha,
                entries = sorted,
            )
        }

        fun readFileOrNull(file: File): PiManifest? {
            if (!file.isFile) return null
            return runCatching { parseJson(file.readText(Charsets.UTF_8)) }
                .onFailure { Timber.w(it, "Failed to parse PI manifest at %s", file.absolutePath) }
                .getOrNull()
        }

        /** 原子写盘，避免中途掉电留下半截 JSON */
        fun writeAtomically(file: File, manifest: PiManifest) {
            file.parentFile?.mkdirs()
            val tmp = File(file.parentFile, "${file.name}.tmp")
            val encoded = toJson(manifest)
            tmp.writeText(encoded, Charsets.UTF_8)
            if (!tmp.renameTo(file)) {
                // Windows 或部分 FUSE 存储上 renameTo 不覆盖已存在目标，回退直接覆盖再清理临时文件
                file.writeText(encoded, Charsets.UTF_8)
                tmp.delete()
            }
        }

        fun sha256OfFile(file: File): Pair<Long, String> =
            file.inputStream().use(::sha256OfStream)

        fun sha256OfStream(input: InputStream): Pair<Long, String> {
            val digest = MessageDigest.getInstance("SHA-256")
            val buffer = ByteArray(HASH_BUFFER_BYTES)
            var total = 0L
            while (true) {
                val read = input.read(buffer)
                if (read <= 0) break
                digest.update(buffer, 0, read)
                total += read
            }
            return total to digest.digest().toLowerHex()
        }

        fun sha256OfBytes(bytes: ByteArray): String =
            MessageDigest.getInstance("SHA-256").digest(bytes).toLowerHex()

        /** 扫描磁盘目录构建受管清单（始终排除受保护根条目如 `overrides/`） */
        fun buildFromDirectory(piRoot: File, includedRoots: Set<String>? = null): PiManifest {
            if (!piRoot.isDirectory) return fromEntries(emptyList())
            val entries = mutableListOf<PiManifestEntry>()
            val topChildren = piRoot.listFiles().orEmpty()
            for (child in topChildren) {
                val topName = child.name
                if (topName in PiInstaller.PROTECTED_ROOT_ENTRIES) continue
                if (includedRoots != null && topName !in includedRoots) continue
                if (child.isFile) {
                    val (size, sha) = sha256OfFile(child)
                    entries += PiManifestEntry(path = topName, size = size, sha256 = sha)
                } else if (child.isDirectory) {
                    child.walkTopDown().forEach { file ->
                        if (!file.isFile) return@forEach
                        val rel = file.relativeTo(piRoot).invariantSeparatorsPath
                        val (size, sha) = sha256OfFile(file)
                        entries += PiManifestEntry(path = rel, size = size, sha256 = sha)
                    }
                }
            }
            return fromEntries(entries)
        }

        /**
         * 优先读取内置 `assets/pi-manifest.json`；当单测内存包无清单时自动回退至 `openArchive()` 或 `manifest()` 构造内存清单。
         */
        fun buildFromPackage(pkg: PiPackage): PiManifest {
            pkg.openManifest()?.let { stream ->
                val parsed = runCatching {
                    stream.use { parseJson(it.bufferedReader(Charsets.UTF_8).readText()) }
                }.onFailure {
                    Timber.w(it, "Invalid bundled pi-manifest.json; falling back to dynamic package scan")
                }.getOrNull()
                if (parsed != null) return parsed
            }

            val archive = pkg.openArchive()
            if (archive != null) {
                val list = mutableListOf<PiManifestEntry>()
                ZipInputStream(archive).use { zip ->
                    while (true) {
                        val entry = zip.nextEntry ?: break
                        if (entry.isDirectory) {
                            zip.closeEntry()
                            continue
                        }
                        val clean = ZipSafety.sanitizeEntryName(entry.name)
                        if (clean.substringBefore('/') in PiInstaller.PROTECTED_ROOT_ENTRIES) {
                            zip.closeEntry()
                            continue
                        }
                        val (size, sha) = sha256OfStream(zip)
                        list += PiManifestEntry(path = clean, size = size, sha256 = sha)
                        zip.closeEntry()
                    }
                }
                return fromEntries(list)
            }

            val list = mutableListOf<PiManifestEntry>()
            for (rawPath in pkg.manifest()) {
                val clean = ZipSafety.sanitizeEntryName(rawPath)
                if (clean.substringBefore('/') in PiInstaller.PROTECTED_ROOT_ENTRIES) continue
                val (size, sha) = pkg.open(rawPath).use(::sha256OfStream)
                list += PiManifestEntry(path = clean, size = size, sha256 = sha)
            }
            return fromEntries(list)
        }
    }
}

internal fun ByteArray.toLowerHex(): String = buildString(size * 2) {
    for (b in this@toLowerHex) {
        val v = b.toInt() and 0xFF
        append(HEX_CHARS_LOWER[v ushr 4])
        append(HEX_CHARS_LOWER[v and 0x0F])
    }
}

private const val HEX_CHARS_LOWER = "0123456789abcdef"

/** 串行化外部存储 `AppPaths.ROOT` 下 PI 安装、同步、热导入与清理，防并发删掉活跃 staging 目录 */
internal object PiStorageLock
