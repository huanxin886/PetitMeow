package com.aliothmoon.maafw.gradle

import com.android.build.api.variant.ApplicationAndroidComponentsExtension
import kotlinx.serialization.json.buildJsonArray
import kotlinx.serialization.json.buildJsonObject
import kotlinx.serialization.json.put
import org.gradle.api.GradleException
import org.gradle.api.Plugin
import org.gradle.api.Project
import org.gradle.api.tasks.PathSensitivity
import org.gradle.api.tasks.Sync
import org.gradle.api.tasks.bundling.Zip
import org.gradle.api.tasks.testing.Test
import org.gradle.kotlin.dsl.configure
import org.gradle.kotlin.dsl.register
import org.gradle.kotlin.dsl.withType
import java.io.File
import java.security.MessageDigest
import java.util.zip.ZipFile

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
            val piAssetsDir = layout.buildDirectory.dir("generated/piAssets")
            val piDir = piAssetsDir.map { it.dir("pi") }
            val packedDir = piAssetsDir.map { it.dir("packed") }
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
                    doFirst {
                        logger.warn("no PI configured (pi.profile in local.properties or PI_PROFILE), the build output will not contain a PI")
                    }
                }
            }

            // Not inside packPiArchive: an empty piDir turns that task NO-SOURCE so its actions never
            // run, and directories left empty by include/exclude would silently vanish under includeEmptyDirs = false
            val verifyPiAssets = tasks.register("verifyPiAssets") {
                group = "verification"
                description = "Fail packaging when the synced PI tree lacks a resource directory declared for Android or a model the inference backend needs"
                dependsOn(syncPiAssets)
                onlyIf { assetsSourceDir != null }
                doLast {
                    val root = piDir.get().asFile
                    val sourceRoot = assetsSourceDir?.let { file(it) }
                    val problems = verifySyncedPiAssets(
                        piRoot = root,
                        inferenceBackend = profile.inferenceBackend,
                        allowModelOnlyEmpty = !bundleModels,
                        sourceRoot = sourceRoot,
                    )
                    if (problems.isNotEmpty()) {
                        throw GradleException(
                            "the synced PI tree in $root is incomplete (check include/exclude and inference in the profile)\n" +
                                problems.joinToString("\n") { "  - $it" },
                        )
                    }
                }
            }

            val manifestFile = packedDir.map { it.file(PI_MANIFEST_FILE_NAME) }

            val packPiArchive = tasks.register<Zip>("packPiArchive") {
                group = "build"
                description = "Pack the synced PI tree into assets/pi.zip and deterministic assets/pi-manifest.json"
                dependsOn(syncPiAssets, verifyPiAssets)
                from(piDir)
                destinationDirectory.set(packedDir)
                archiveFileName.set("pi.zip")
                includeEmptyDirs = false
                outputs.file(manifestFile)
                doLast {
                    val archive = archiveFile.get().asFile
                    val outManifest = manifestFile.get().asFile
                    val manifest = writePiManifestForZip(archive, outManifest)
                    logger.lifecycle(
                        "PI archive pi.zip  ${archive.length().toSizeText()}  ${manifest.entries.size} entries  " +
                            "manifest=${manifest.manifestSha256.take(12)}",
                    )
                }
            }

            // 不挂接 preBuild，仅在打包 merge*Assets 时触发同步/校验/打包 88 MiB pi.zip，
            // 使纯 :app:compileDebugKotlin 与 :app:testDebugUnitTest 彻底跳过重资产 I/O。
            packedDir.get().asFile.mkdirs()

            extensions.configure<ApplicationAndroidComponentsExtension> {
                onVariants { variant ->
                    variant.sources.assets?.addStaticSourceDirectory(
                        packedDir.get().asFile.absolutePath
                    )
                }
            }

            tasks.matching { it.name.startsWith("merge") && it.name.endsWith("Assets") }
                .configureEach {
                    inputs.files(packedDir.map { it.asFileTree })
                        .withPathSensitivity(PathSensitivity.RELATIVE)
                    dependsOn(verifyPiAssets, packPiArchive)
                }

            // Gradle 9 要求读取 variant.sources.assets 的 Lint 任务声明显式顺序边；
            // 使用 mustRunAfter 消除 assembleRelease 下 LintModelWriterTask 隐式依赖报错，且不影响纯单测跳过重资产。
            tasks.matching { it.name.contains("lint", ignoreCase = true) }
                .configureEach {
                    mustRunAfter(packPiArchive)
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

internal const val PI_MANIFEST_FILE_NAME = "pi-manifest.json"
internal const val PI_MANIFEST_SCHEMA_VERSION = 1

private val PROTECTED_ROOT_ENTRIES: Set<String> = setOf("overrides")
private const val HASH_BUFFER_BYTES = 64 * 1024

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
    val sorted = byPath.values.sortedWith(compareBy { it.path })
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
