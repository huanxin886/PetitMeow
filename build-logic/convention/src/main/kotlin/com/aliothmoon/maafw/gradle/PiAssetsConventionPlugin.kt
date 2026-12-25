package com.aliothmoon.maafw.gradle

import com.android.build.api.variant.ApplicationAndroidComponentsExtension
import kotlinx.serialization.ExperimentalSerializationApi
import kotlinx.serialization.json.Json
import kotlinx.serialization.json.JsonElement
import kotlinx.serialization.json.buildJsonArray
import kotlinx.serialization.json.buildJsonObject
import kotlinx.serialization.json.put
import org.gradle.api.DefaultTask
import org.gradle.api.GradleException
import org.gradle.api.Plugin
import org.gradle.api.Project
import org.gradle.api.file.DirectoryProperty
import org.gradle.api.file.RegularFileProperty
import org.gradle.api.provider.Property
import org.gradle.api.tasks.Input
import org.gradle.api.tasks.InputDirectory
import org.gradle.api.tasks.InputFile
import org.gradle.api.tasks.Optional
import org.gradle.api.tasks.OutputDirectory
import org.gradle.api.tasks.OutputFile
import org.gradle.api.tasks.PathSensitive
import org.gradle.api.tasks.PathSensitivity
import org.gradle.api.tasks.Sync
import org.gradle.api.tasks.TaskAction
import org.gradle.api.tasks.testing.Test
import org.gradle.kotlin.dsl.configure
import org.gradle.kotlin.dsl.register
import org.gradle.kotlin.dsl.withType
import java.io.BufferedOutputStream
import java.io.File
import java.io.FileOutputStream
import java.nio.file.Files
import java.nio.file.StandardCopyOption
import java.nio.file.attribute.FileTime
import java.security.MessageDigest
import java.util.zip.CRC32
import java.util.zip.ZipEntry
import java.util.zip.ZipFile
import java.util.zip.ZipOutputStream

/**
 * The chain that syncs the external PI project into a single archive; apply after
 * maafw.android.application. Which PI and which parts of it come from the build profile,
 * see [BuildProfile]
 *
 * Loose assets are rewritten by AAPT (`<dir>_*` dropped, `.*` dropped, `.gz` decompressed).
 * Same reason agent runtimes ship as bundle.zip: syncPiAssets -> packPiArchive -> assets/pi.zip
 */
class PiAssetsConventionPlugin : Plugin<Project> {
    override fun apply(target: Project) {
        with(target) {
            val profile = buildProfile()
            val assetsSourceDir = profile.assetsDir
            val hasAssets = assetsSourceDir != null
            val piAssetsDir = layout.buildDirectory.dir("generated/piAssets")
            val piDir = piAssetsDir.map { it.dir("pi") }
            val packedDir = piAssetsDir.map { it.dir("packed") }
            val verifyMarkerFile = layout.buildDirectory.file("intermediates/pi_assets/verified.txt")
            val includePatterns = profile.piInclude
            val bundleModels = bundleModelsSetting()
            val excludePatterns = if (bundleModels) {
                profile.piExclude
            } else {
                profile.piExclude + MODEL_EXCLUDE_PATTERNS
            }

            val syncPiAssets = tasks.register<Sync>("syncPiAssets") {
                group = "build"
                description = "Sync the configured PI project into the generated PI tree"
                into(piDir)
                if (assetsSourceDir != null) {
                    from(assetsSourceDir) {
                        includePatterns.forEach { include(it) }
                        // Exclude wins over include in Gradle, which is what carves heavy files
                        // back out of an otherwise wholesale directory
                        excludePatterns.forEach { exclude(it) }
                        // Always on, on top of whatever the profile says: the include list already
                        // keeps them out, pruning explicitly only avoids walking .git and other
                        // large directories of the upstream repo
                        exclude(".git/**", "node_modules/**", ".venv/**", "__pycache__/**")
                    }
                } else {
                    // Soft failure: unit tests read src/test/fixtures and must not be blocked by PI config
                    // A package without a PI ends up in ProjectState.Error at runtime
                    attachMissingPiWarning(this)
                }
            }

            // 独立强类型校验任务：声明 @Input/@Output 支持增量跳过，且兼容配置缓存
            val verifyPiAssets = tasks.register<VerifyPiAssetsTask>("verifyPiAssets") {
                group = "verification"
                description = "Fail packaging when the synced PI tree lacks a resource directory declared for Android or a model the inference backend needs"
                dependsOn(syncPiAssets)
                onlyIf { hasAssets }
                if (hasAssets) {
                    this.piDir.set(piDir)
                    sourceRootPath.set(file(assetsSourceDir!!).absolutePath)
                }
                inferenceBackend.set(profile.inferenceBackend)
                allowModelOnlyEmpty.set(!bundleModels)
                markerFile.set(verifyMarkerFile)
            }

            // 单遍写出确定性 pi.zip（PNG 使用 STORED、interface.json 压缩为 compact）并同步流式计算 SHA-256，
            // 彻底消除旧版写完 35 MiB pi.zip 后立刻全量解压重读算哈希的双倍 I/O。
            val packPiArchive = tasks.register<PackPiArchiveTask>("packPiArchive") {
                group = "build"
                description = "Pack the synced PI tree into deterministic assets/pi.zip and assets/pi-manifest.json in a single pass"
                dependsOn(syncPiAssets)
                if (hasAssets) {
                    this.piDir.set(piDir)
                    verifyMarker.set(verifyPiAssets.flatMap { it.markerFile })
                }
                outputDir.set(packedDir)
            }

            // 通过 AGP addGeneratedSourceDirectory 挂载每变体硬链接中转任务：
            // 1) 消除配置期 packedDir.mkdirs() 副作用；
            // 2) 由 AGP 自动建立 merge*Assets / lint 任务依赖，不再手写 tasks.matching 钩子；
            // 3) 纯 :app:compileDebugKotlin 与 :app:testDebugUnitTest 仍完全跳过重资产同步与打包。
            extensions.configure<ApplicationAndroidComponentsExtension> {
                onVariants { variant ->
                    val variantName = variant.name.replaceFirstChar { it.uppercase() }
                    val stageTask = tasks.register<StagePiArchiveTask>("stage${variantName}PiAssets") {
                        group = "build"
                        description = "Stage packed PI archive into ${variant.name} generated assets"
                        this.packedDir.set(packPiArchive.flatMap { it.outputDir })
                    }
                    variant.sources.assets?.addGeneratedSourceDirectory(
                        stageTask,
                        StagePiArchiveTask::outputDir,
                    )
                }
            }

            // 仅约束执行顺序而不增加依赖：当同一命令显式联跑 verifyPiAssets 与单测时，确保 pi/ 落盘后再跑单测；
            // 同时向单测注入已解析的 PI 源码目录与轻量 JSON 输入指纹，使单跑 :app:testDebugUnitTest 在干净环境/CI
            // 下无需 syncPiAssets / packPiArchive 即可实时校验最新 PI 契约且绝不误读陈旧快照。
            tasks.withType<Test>().configureEach {
                mustRunAfter(syncPiAssets)
                if (assetsSourceDir != null) {
                    val piSourceFile = file(assetsSourceDir)
                    systemProperty("petit.pi.sourceDir", piSourceFile.absolutePath)
                    inputs.files(
                        fileTree(piSourceFile) {
                            include("interface.json", "manifest.json", "**/*.json")
                            exclude(".git/**", "node_modules/**", ".venv/**", "__pycache__/**")
                        },
                    ).withPathSensitivity(PathSensitivity.RELATIVE)
                }
            }
        }
    }
}

private fun attachMissingPiWarning(task: Sync) {
    task.doFirst {
        logger.warn("no PI configured (pi.profile in local.properties or PI_PROFILE), the build output will not contain a PI")
    }
}

abstract class VerifyPiAssetsTask : DefaultTask() {
    @get:Optional
    @get:InputDirectory
    @get:PathSensitive(PathSensitivity.RELATIVE)
    abstract val piDir: DirectoryProperty

    @get:Optional
    @get:Input
    abstract val sourceRootPath: Property<String>

    @get:Input
    abstract val inferenceBackend: Property<String>

    @get:Input
    abstract val allowModelOnlyEmpty: Property<Boolean>

    @get:OutputFile
    abstract val markerFile: RegularFileProperty

    @TaskAction
    fun verify() {
        val root = piDir.orNull?.asFile ?: return
        val sourceRoot = sourceRootPath.orNull?.takeIf { it.isNotBlank() }?.let(::File)
        val problems = verifySyncedPiAssets(
            piRoot = root,
            inferenceBackend = inferenceBackend.get(),
            allowModelOnlyEmpty = allowModelOnlyEmpty.get(),
            sourceRoot = sourceRoot,
        )
        if (problems.isNotEmpty()) {
            throw GradleException(
                "the synced PI tree in $root is incomplete (check include/exclude and inference in the profile)\n" +
                    problems.joinToString("\n") { "  - $it" },
            )
        }
        markerFile.get().asFile.apply {
            parentFile.mkdirs()
            writeText("verified\n", Charsets.UTF_8)
        }
    }
}

abstract class PackPiArchiveTask : DefaultTask() {
    @get:Optional
    @get:InputDirectory
    @get:PathSensitive(PathSensitivity.RELATIVE)
    abstract val piDir: DirectoryProperty

    @get:Optional
    @get:InputFile
    @get:PathSensitive(PathSensitivity.NONE)
    abstract val verifyMarker: RegularFileProperty

    @get:OutputDirectory
    abstract val outputDir: DirectoryProperty

    @TaskAction
    fun pack() {
        val outDir = outputDir.get().asFile
        outDir.deleteRecursively()
        outDir.mkdirs()

        val root = piDir.orNull?.asFile
        if (root == null || !root.isDirectory) return

        val archive = File(outDir, "pi.zip")
        val outManifest = File(outDir, PI_MANIFEST_FILE_NAME)
        val manifest = packPiArchiveTreeToZipAndManifest(root, archive, outManifest)
        logger.lifecycle(
            "PI archive pi.zip  ${archive.length().toSizeText()}  ${manifest.entries.size} entries  " +
                "manifest=${manifest.manifestSha256.take(12)}",
        )
    }
}

/**
 * 将共享的 `pi.zip` 与 `pi-manifest.json` 挂载到 AGP 按变体管理的 generated assets 目录；
 * 同卷优先创建硬链接（毫秒级且零额外磁盘占用），跨卷或不支持硬链接的文件系统自动回退复制。
 */
abstract class StagePiArchiveTask : DefaultTask() {
    @get:InputDirectory
    @get:PathSensitive(PathSensitivity.RELATIVE)
    abstract val packedDir: DirectoryProperty

    @get:OutputDirectory
    abstract val outputDir: DirectoryProperty

    @TaskAction
    fun stage() {
        val srcDir = packedDir.get().asFile
        val dstDir = outputDir.get().asFile
        dstDir.deleteRecursively()
        dstDir.mkdirs()

        srcDir.listFiles().orEmpty()
            .filter { it.isFile }
            .sortedBy { it.name }
            .forEach { src ->
                val dst = File(dstDir, src.name)
                try {
                    Files.createLink(dst.toPath(), src.toPath())
                } catch (_: Exception) {
                    Files.copy(src.toPath(), dst.toPath(), StandardCopyOption.REPLACE_EXISTING)
                }
            }
    }
}

internal const val PI_MANIFEST_FILE_NAME = "pi-manifest.json"
internal const val PI_MANIFEST_SCHEMA_VERSION = 1

private val PROTECTED_ROOT_ENTRIES: Set<String> = setOf("overrides")
private const val HASH_BUFFER_BYTES = 64 * 1024
// 固定 DOS 纪元时间戳（1980-01-01T00:00:00Z），确保 pi.zip 跨构建与跨机器逐字节可复现
private val DETERMINISTIC_ZIP_TIME: FileTime = FileTime.fromMillis(315_532_800_000L)

@OptIn(ExperimentalSerializationApi::class)
private val lenientPiJson = Json {
    ignoreUnknownKeys = true
    allowComments = true
    allowTrailingComma = true
}

private val compactPiJson = Json

internal data class PiArchiveManifestEntry(
    val path: String,
    val size: Long,
    val sha256: String,
)

internal data class PiArchiveManifest(
    val schemaVersion: Int,
    val manifestSha256: String,
    val entries: List<PiArchiveManifestEntry>,
)

/**
 * 单遍遍历已同步的 PI 目录树，按字典序写出确定性 `pi.zip` 并同步计算 `pi-manifest.json`：
 * - 已压缩的 `.png` 资源采用 `STORED`（零无效 DEFLATE CPU 开销）；
 * - 顶层 `interface.json` 在打包态压缩为 compact JSON（仓库源文件保持可读缩进不变）；
 * - 所有条目在写入 ZIP 的同一遍流式读取中完成 SHA-256 哈希，避免落盘后再解压重读。
 */
internal fun packPiArchiveTreeToZipAndManifest(
    piRoot: File,
    archive: File,
    manifestFile: File,
): PiArchiveManifest {
    val files = piRoot.walkTopDown()
        .filter { it.isFile }
        .map { file ->
            val rel = file.relativeTo(piRoot).invariantSeparatorsPath.trimStart('/')
            rel to file
        }
        .filter { (rel, _) -> rel.isNotEmpty() }
        .sortedBy { (rel, _) -> rel }
        .toList()

    archive.parentFile?.mkdirs()
    val manifestEntries = ArrayList<PiArchiveManifestEntry>(files.size)
    val buffer = ByteArray(HASH_BUFFER_BYTES)

    ZipOutputStream(BufferedOutputStream(FileOutputStream(archive), HASH_BUFFER_BYTES)).use { zos ->
        for ((relPath, file) in files) {
            val isProtected = relPath.substringBefore('/') in PROTECTED_ROOT_ENTRIES
            val entry = ZipEntry(relPath).apply {
                lastModifiedTime = DETERMINISTIC_ZIP_TIME
            }

            val digest = MessageDigest.getInstance("SHA-256")
            var totalBytes = 0L

            if (relPath == "interface.json") {
                val compacted = compactInterfaceJsonBytes(file)
                entry.method = ZipEntry.DEFLATED
                zos.putNextEntry(entry)
                zos.write(compacted)
                zos.closeEntry()
                digest.update(compacted)
                totalBytes = compacted.size.toLong()
            } else if (relPath.endsWith(".png", ignoreCase = true)) {
                val raw = file.readBytes()
                val crc = CRC32().apply { update(raw) }
                entry.method = ZipEntry.STORED
                entry.size = raw.size.toLong()
                entry.compressedSize = raw.size.toLong()
                entry.crc = crc.value
                zos.putNextEntry(entry)
                zos.write(raw)
                zos.closeEntry()
                digest.update(raw)
                totalBytes = raw.size.toLong()
            } else {
                entry.method = ZipEntry.DEFLATED
                zos.putNextEntry(entry)
                file.inputStream().use { input ->
                    while (true) {
                        val read = input.read(buffer)
                        if (read <= 0) break
                        zos.write(buffer, 0, read)
                        digest.update(buffer, 0, read)
                        totalBytes += read
                    }
                }
                zos.closeEntry()
            }

            if (!isProtected) {
                manifestEntries.add(
                    PiArchiveManifestEntry(
                        path = relPath,
                        size = totalBytes,
                        sha256 = digest.digest().toLowerHex(),
                    ),
                )
            }
        }
    }

    val manifest = finalizePiArchiveManifest(manifestEntries)
    manifestFile.parentFile?.mkdirs()
    manifestFile.writeText(encodePiManifestJson(manifest), Charsets.UTF_8)
    return manifest
}

private fun compactInterfaceJsonBytes(file: File): ByteArray {
    val rawText = file.readText(Charsets.UTF_8)
    val parsed = lenientPiJson.parseToJsonElement(rawText)
    return compactPiJson.encodeToString(JsonElement.serializer(), parsed).toByteArray(Charsets.UTF_8)
}

private fun finalizePiArchiveManifest(entries: List<PiArchiveManifestEntry>): PiArchiveManifest {
    val sorted = entries.sortedWith(compareBy { it.path })
    val manifestDigest = MessageDigest.getInstance("SHA-256")
    for (item in sorted) {
        manifestDigest.update("${item.path}\t${item.size}\t${item.sha256}\n".toByteArray(Charsets.UTF_8))
    }
    return PiArchiveManifest(
        schemaVersion = PI_MANIFEST_SCHEMA_VERSION,
        manifestSha256 = manifestDigest.digest().toLowerHex(),
        entries = sorted,
    )
}

/**
 * 读取已打包的 `pi.zip`，生成确定性文件清单（严禁包含时间戳以保证 Gradle 构建缓存命中）。
 * 与 app 侧 `PiManifest.computeManifestSha256` 保持逐字节一致的哈希算法。
 */
internal fun buildPiManifestFromZip(archive: File): PiArchiveManifest {
    val byPath = linkedMapOf<String, PiArchiveManifestEntry>()
    val buffer = ByteArray(HASH_BUFFER_BYTES)
    ZipFile(archive).use { zip ->
        val enumEntries = zip.entries()
        while (enumEntries.hasMoreElements()) {
            val entry = enumEntries.nextElement()
            if (entry.isDirectory) continue
            val normalized = entry.name.replace('\\', '/').trimStart('/')
            if (normalized.isEmpty()) continue
            val root = normalized.substringBefore('/')
            if (root in PROTECTED_ROOT_ENTRIES) continue

            val digest = MessageDigest.getInstance("SHA-256")
            var totalBytes = 0L
            zip.getInputStream(entry).use { input ->
                while (true) {
                    val read = input.read(buffer)
                    if (read <= 0) break
                    digest.update(buffer, 0, read)
                    totalBytes += read
                }
            }
            byPath[normalized] = PiArchiveManifestEntry(
                path = normalized,
                size = totalBytes,
                sha256 = digest.digest().toLowerHex(),
            )
        }
    }
    return finalizePiArchiveManifest(byPath.values.toList())
}

internal fun encodePiManifestJson(manifest: PiArchiveManifest): String =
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

internal fun writePiManifestForZip(archive: File, manifestFile: File): PiArchiveManifest {
    val manifest = buildPiManifestFromZip(archive)
    manifestFile.parentFile?.mkdirs()
    manifestFile.writeText(encodePiManifestJson(manifest), Charsets.UTF_8)
    return manifest
}

private fun ByteArray.toLowerHex(): String = buildString(size * 2) {
    for (b in this@toLowerHex) {
        val v = b.toInt() and 0xFF
        append(HEX_CHARS[v ushr 4])
        append(HEX_CHARS[v and 0x0F])
    }
}

private const val HEX_CHARS = "0123456789abcdef"
