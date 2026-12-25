package com.aliothmoon.maafw.gradle

import com.android.build.api.variant.ApplicationAndroidComponentsExtension
import org.gradle.api.DefaultTask
import org.gradle.api.GradleException
import org.gradle.api.Plugin
import org.gradle.api.Project
import org.gradle.api.file.ConfigurableFileCollection
import org.gradle.api.file.DirectoryProperty
import org.gradle.api.file.FileSystemOperations
import org.gradle.api.file.RegularFileProperty
import org.gradle.api.provider.ListProperty
import org.gradle.api.provider.Property
import org.gradle.api.tasks.Input
import org.gradle.api.tasks.InputDirectory
import org.gradle.api.tasks.InputFile
import org.gradle.api.tasks.InputFiles
import org.gradle.api.tasks.Optional
import org.gradle.api.tasks.OutputDirectory
import org.gradle.api.tasks.OutputFile
import org.gradle.api.tasks.PathSensitive
import org.gradle.api.tasks.PathSensitivity
import org.gradle.api.tasks.TaskAction
import org.gradle.api.tasks.bundling.Zip
import org.gradle.kotlin.dsl.configure
import org.gradle.kotlin.dsl.register
import java.io.File
import java.security.MessageDigest
import javax.inject.Inject

/**
 * 按当前构建变体实际目标 ABI 裁剪 profile 的 `agent.abi` 列表：
 * 使单 ABI 构建（如 `fast-build.ps1 -Abi arm64-v8a` 或 CI 单 ABI 腿）只校验与同步所需 ABI，
 * 不再被未构建的另一个 ABI 阻断。
 */
internal fun resolveAgentAbiPatterns(
    profilePatterns: List<String>,
    targetAbis: List<String>,
): List<String> {
    if (profilePatterns.isEmpty()) return emptyList()
    val distinctTargets = targetAbis.distinct()
    if ("*" in profilePatterns) return distinctTargets
    return profilePatterns
        .filter { pattern -> distinctTargets.any { abi -> abiMatchesPattern(abi, pattern) } }
        .distinct()
}

private fun abiMatchesPattern(abi: String, pattern: String): Boolean {
    if (pattern == abi) return true
    if ('*' !in pattern) return false
    val regex = Regex("^" + Regex.escape(pattern).replace("\\*", ".*") + "$")
    return regex.matches(abi)
}

/**
 * The chain that packs the external agent runtime; apply after maafw.android.application
 * Its source directory comes from the build profile, see [BuildProfile]
 * Leaving it unset means no agent runtime in the package: a PI that declares an agent then fails
 * in prepare(), the build itself does not stop
 * An agent.abi entry missing a runtime's files or executable fails packaging, compilation still runs
 * Full wiring steps live in docs/agent-integration.md
 */
class AgentRuntimeConventionPlugin : Plugin<Project> {
    override fun apply(target: Project) {
        with(target) {
            val profile = buildProfile()
            val agentSourceDir = profile.agentSourceDir
            val agentAbiPatterns = profile.agentAbi
            val agentRuntimes = profile.agentRuntimes
            val hasRuntimes = agentRuntimes.isNotEmpty()
            val declaresBundleRuntime = agentRuntimes.any { it.location == AGENT_LOCATION_BUNDLE }

            val debugAbis = abiSetting("build.debugAbi", fallbackKey = "build.abi")
            val releaseAbis = abiSetting("build.releaseAbi", fallbackKey = "build.abi")
            val injectedAbis = providers.gradleProperty("android.injected.build.abi")
                .orNull
                .orEmpty()
                .split(',')
                .map(String::trim)
                .filter(String::isNotEmpty)

            val descriptorDir = layout.buildDirectory.dir("generated/agentDescriptor")
            val descriptor = agentRuntimes.takeIf { it.isNotEmpty() }?.toDescriptorJson().orEmpty()
            val runtimeSpecEntries = agentRuntimes.map { "${it.location}|${it.executable}" }

            val writeAgentDescriptor = tasks.register<WriteAgentDescriptorTask>("writeAgentDescriptor") {
                group = "build"
                description = "Write the agent runtime descriptor declared by the profile"
                descriptorJson.set(descriptor)
                outputDir.set(descriptorDir)
            }

            // 按变体注册校验与同步任务并通过 AGP addGeneratedSourceDirectory 挂载：
            // 1) 每个变体仅校验/同步自身目标 ABI（支持单 ABI 快速迭代与 CI 单腿编译）；
            // 2) 全任务使用强类型 @Input/@Output，支持增量跳过并完全兼容配置缓存；
            // 3) 不挂接 preBuild，纯 Kotlin 编译与 JVM 单元测试完全跳过 agent 校验与同步。
            extensions.configure<ApplicationAndroidComponentsExtension> {
                onVariants { variant ->
                    val variantName = variant.name.replaceFirstChar { it.uppercase() }
                    val targetAbis = when {
                        injectedAbis.isNotEmpty() -> injectedAbis
                        variant.buildType == "debug" -> debugAbis
                        else -> releaseAbis
                    }
                    val effectiveAbis = resolveAgentAbiPatterns(agentAbiPatterns, targetAbis)

                    val verifyTask = tasks.register<VerifyAgentRuntimesTask>("verify${variantName}AgentRuntimes") {
                        group = "verification"
                        description = "Verify agent runtime binaries for ${variant.name} target ABIs (${targetAbis.joinToString()})"
                        onlyIf { hasRuntimes }
                        if (hasRuntimes && agentSourceDir != null) {
                            sourceDirPath.set(agentSourceDir)
                            effectiveAbis.forEach { abi ->
                                agentFiles.from(fileTree(agentSourceDir) {
                                    include("$abi/jniLibs/**")
                                    if (declaresBundleRuntime) {
                                        include("$abi/bundle/**")
                                    }
                                })
                            }
                        }
                        profileAbiPatterns.set(agentAbiPatterns)
                        targetAbiList.set(targetAbis)
                        effectiveAbiPatterns.set(effectiveAbis)
                        runtimeSpecs.set(runtimeSpecEntries)
                        markerFile.set(
                            layout.buildDirectory.file("intermediates/agent_runtimes/${variant.name}/verified.txt"),
                        )
                    }

                    val syncJniLibs = tasks.register<SyncAgentJniLibsTask>("sync${variantName}AgentJniLibs") {
                        group = "build"
                        description = "Sync configured agent jniLibs for ${variant.name}"
                        if (hasRuntimes) {
                            verifyMarker.set(verifyTask.flatMap { it.markerFile })
                        }
                        if (agentSourceDir != null && effectiveAbis.isNotEmpty()) {
                            sourceRootPath.set(agentSourceDir)
                            effectiveAbis.forEach { abi ->
                                sourceFiles.from(fileTree(agentSourceDir) { include("$abi/jniLibs/**") })
                            }
                        }
                        abiPatterns.set(effectiveAbis)
                    }

                    val packBundles = if (declaresBundleRuntime) {
                        tasks.register<Zip>("pack${variantName}AgentBundles") {
                            group = "build"
                            description = "Pack the configured agent bundles for ${variant.name}"
                            destinationDirectory.set(layout.buildDirectory.dir("generated/agentBundle/${variant.name}"))
                            archiveFileName.set("bundle.zip")
                            isPreserveFileTimestamps = false
                            isReproducibleFileOrder = true
                            if (agentSourceDir != null) {
                                effectiveAbis.forEach { abi ->
                                    from(fileTree(agentSourceDir) { include("$abi/bundle/**") }) {
                                        eachFile { path = path.replaceFirst("/bundle/", "/") }
                                        includeEmptyDirs = false
                                    }
                                }
                            }
                        }
                    } else {
                        null
                    }

                    val writeIndex = if (packBundles != null) {
                        tasks.register<WriteAgentIndexTask>("write${variantName}AgentIndex") {
                            group = "build"
                            description = "Hash the packed agent bundle for ${variant.name}"
                            if (hasRuntimes) {
                                verifyMarker.set(verifyTask.flatMap { it.markerFile })
                            }
                            bundleZip.from(packBundles.flatMap { it.archiveFile })
                            outputDir.set(layout.buildDirectory.dir("generated/agentIndex/${variant.name}"))
                        }
                    } else {
                        null
                    }

                    val syncAssets = tasks.register<SyncAgentAssetsTask>("sync${variantName}AgentAssets") {
                        group = "build"
                        description = "Stage generated agent runtime assets for ${variant.name}"
                        if (hasRuntimes) {
                            verifyMarker.set(verifyTask.flatMap { it.markerFile })
                        }
                        this.descriptorDir.set(writeAgentDescriptor.flatMap { it.outputDir })
                        if (packBundles != null && writeIndex != null) {
                            bundleZip.from(packBundles.flatMap { it.archiveFile })
                            indexDir.set(writeIndex.flatMap { it.outputDir })
                        }
                    }

                    variant.sources.jniLibs?.addGeneratedSourceDirectory(
                        syncJniLibs,
                        SyncAgentJniLibsTask::outputDir,
                    )
                    variant.sources.assets?.addGeneratedSourceDirectory(
                        syncAssets,
                        SyncAgentAssetsTask::outputDir,
                    )
                }
            }
        }
    }
}

abstract class WriteAgentDescriptorTask : DefaultTask() {
    @get:Input
    abstract val descriptorJson: Property<String>

    @get:OutputDirectory
    abstract val outputDir: DirectoryProperty

    @TaskAction
    fun write() {
        val dir = outputDir.get().asFile
        dir.deleteRecursively()
        dir.mkdirs()
        val content = descriptorJson.get()
        if (content.isNotEmpty()) {
            File(dir, "agent-runtime.json").writeText(content, Charsets.UTF_8)
        }
    }
}

abstract class VerifyAgentRuntimesTask : DefaultTask() {
    @get:Optional
    @get:InputFiles
    @get:PathSensitive(PathSensitivity.RELATIVE)
    abstract val agentFiles: ConfigurableFileCollection

    @get:Optional
    @get:Input
    abstract val sourceDirPath: Property<String>

    @get:Input
    abstract val profileAbiPatterns: ListProperty<String>

    @get:Input
    abstract val targetAbiList: ListProperty<String>

    @get:Input
    abstract val effectiveAbiPatterns: ListProperty<String>

    @get:Input
    abstract val runtimeSpecs: ListProperty<String>

    @get:OutputFile
    abstract val markerFile: RegularFileProperty

    @TaskAction
    fun verify() {
        val profilePatterns = profileAbiPatterns.get()
        val targets = targetAbiList.get()
        val effective = effectiveAbiPatterns.get()
        val specs = runtimeSpecs.get()
        if (specs.isEmpty()) return

        if (profilePatterns.isEmpty()) {
            throw GradleException("the profile declares agent runtimes but agent.abi lists no ABI")
        }
        if (effective.isEmpty()) {
            throw GradleException(
                "none of target ABIs $targets match profile agent.abi $profilePatterns",
            )
        }
        val sourceRootRaw = sourceDirPath.orNull
            ?: throw GradleException("agent.runtimes passed without agent.sourceDir")
        val sourceDir = File(sourceRootRaw)

        val problems = mutableListOf<String>()
        specs.forEachIndexed { index, spec ->
            val sep = spec.indexOf('|')
            val location = spec.substring(0, sep)
            val executable = spec.substring(sep + 1)
            val category = if (location == AGENT_LOCATION_BUNDLE) "bundle" else "jniLibs"

            for (pattern in effective) {
                val matchedAbis = matchAbiDirs(sourceDir, pattern, category)
                if (matchedAbis.isEmpty()) {
                    problems += "runtimes[$index]: no $pattern/$category/** files"
                } else {
                    for (abi in matchedAbis) {
                        val expected = File(sourceDir, "$abi/$category/$executable")
                        if (!expected.isFile) {
                            problems += "runtimes[$index]: $abi/$category/$executable is missing"
                        }
                    }
                }
            }
        }

        if (problems.isNotEmpty()) {
            throw GradleException(
                "the agent runtimes in the profile do not match $sourceDir (effective agent.abi: $effective, target ABIs: $targets)\n" +
                    problems.joinToString("\n") { "  - $it" },
            )
        }

        markerFile.get().asFile.apply {
            parentFile.mkdirs()
            writeText("verified:${effective.joinToString(",")}\n", Charsets.UTF_8)
        }
    }

    private fun matchAbiDirs(sourceDir: File, pattern: String, category: String): List<String> {
        if (!sourceDir.isDirectory) return emptyList()
        return sourceDir.listFiles()
            .orEmpty()
            .filter { it.isDirectory && abiMatchesPattern(it.name, pattern) }
            .filter { dir ->
                val catDir = File(dir, category)
                catDir.isDirectory && catDir.walkTopDown().any { it.isFile }
            }
            .map { it.name }
            .sorted()
    }
}

abstract class SyncAgentJniLibsTask : DefaultTask() {
    @get:Inject
    abstract val fs: FileSystemOperations

    @get:Optional
    @get:InputFile
    @get:PathSensitive(PathSensitivity.NONE)
    abstract val verifyMarker: RegularFileProperty

    @get:Optional
    @get:InputFiles
    @get:PathSensitive(PathSensitivity.RELATIVE)
    abstract val sourceFiles: ConfigurableFileCollection

    @get:Optional
    @get:Input
    abstract val sourceRootPath: Property<String>

    @get:Input
    abstract val abiPatterns: ListProperty<String>

    @get:OutputDirectory
    abstract val outputDir: DirectoryProperty

    @TaskAction
    fun sync() {
        val root = sourceRootPath.orNull?.takeIf { it.isNotBlank() }?.let(::File)
        val patterns = abiPatterns.get()
        fs.sync {
            into(outputDir)
            if (root != null && root.isDirectory && patterns.isNotEmpty()) {
                from(root) {
                    patterns.forEach { include("$it/jniLibs/**") }
                    eachFile { path = path.replaceFirst("/jniLibs/", "/") }
                    includeEmptyDirs = false
                }
            }
        }
        outputDir.get().asFile.listFiles().orEmpty()
            .filter { it.isDirectory }
            .sortedBy { it.name }
            .forEach { abi ->
                val libs = abi.listFiles().orEmpty()
                    .filter { it.isFile }
                    .sortedBy { it.name }
                    .joinToString { "${it.name} ${it.length().toSizeText()}" }
                logger.lifecycle("Agent ${abi.name}  $libs")
            }
    }
}

abstract class WriteAgentIndexTask : DefaultTask() {
    @get:Optional
    @get:InputFile
    @get:PathSensitive(PathSensitivity.NONE)
    abstract val verifyMarker: RegularFileProperty

    // 刻意用 InputFiles 而非 InputFile：空 bundle 源触发 NO-SOURCE 时不会产出 zip，
    // 使用文件集合可避免在 VerifyAgentRuntimesTask 给出明确缺文件诊断前提前触发 Gradle 输入校验报错。
    @get:InputFiles
    @get:PathSensitive(PathSensitivity.NONE)
    abstract val bundleZip: ConfigurableFileCollection

    @get:OutputDirectory
    abstract val outputDir: DirectoryProperty

    @TaskAction
    fun write() {
        val dir = outputDir.get().asFile
        dir.deleteRecursively()
        dir.mkdirs()
        val archive = bundleZip.files.firstOrNull { it.isFile } ?: return
        val digest = MessageDigest.getInstance("SHA-256")
        archive.inputStream().use { stream ->
            val buffer = ByteArray(64 * 1024)
            while (true) {
                val read = stream.read(buffer)
                if (read <= 0) break
                digest.update(buffer, 0, read)
            }
        }
        File(dir, "agent.fingerprint").writeText(
            digest.digest().joinToString("") { "%02x".format(it) },
            Charsets.UTF_8,
        )
    }
}

abstract class SyncAgentAssetsTask : DefaultTask() {
    @get:Inject
    abstract val fs: FileSystemOperations

    @get:Optional
    @get:InputFile
    @get:PathSensitive(PathSensitivity.NONE)
    abstract val verifyMarker: RegularFileProperty

    @get:InputDirectory
    @get:PathSensitive(PathSensitivity.RELATIVE)
    abstract val descriptorDir: DirectoryProperty

    @get:InputFiles
    @get:PathSensitive(PathSensitivity.NONE)
    abstract val bundleZip: ConfigurableFileCollection

    @get:Optional
    @get:InputDirectory
    @get:PathSensitive(PathSensitivity.RELATIVE)
    abstract val indexDir: DirectoryProperty

    @get:OutputDirectory
    abstract val outputDir: DirectoryProperty

    @TaskAction
    fun sync() {
        val descriptor = descriptorDir.get().asFile
        val bundle = bundleZip.files.firstOrNull { it.isFile }
        val index = indexDir.orNull?.asFile?.takeIf { it.isDirectory }
        fs.sync {
            into(outputDir)
            from(descriptor) { into("agent") }
            if (bundle != null) {
                from(bundle) { into("agent") }
            }
            if (index != null) {
                from(index)
            }
        }
    }
}
