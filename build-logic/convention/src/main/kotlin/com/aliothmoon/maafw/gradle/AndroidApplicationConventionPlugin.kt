package com.aliothmoon.maafw.gradle

import com.android.build.api.artifact.SingleArtifact
import com.android.build.api.dsl.ApplicationExtension
import com.android.build.api.variant.ApplicationAndroidComponentsExtension
import com.android.build.api.variant.BuiltArtifactsLoader
import org.gradle.api.DefaultTask
import org.gradle.api.Plugin
import org.gradle.api.Project
import org.gradle.api.Task
import org.gradle.api.file.Directory
import org.gradle.api.file.DirectoryProperty
import org.gradle.api.file.RegularFileProperty
import org.gradle.api.provider.Provider
import org.gradle.api.tasks.InputFile
import org.gradle.api.tasks.OutputDirectory
import org.gradle.api.tasks.PathSensitive
import org.gradle.api.tasks.PathSensitivity
import org.gradle.api.tasks.TaskAction
import org.gradle.kotlin.dsl.configure
import org.gradle.kotlin.dsl.getByType
import org.gradle.kotlin.dsl.register
import java.io.File

/** The package every build sits under; a profile only appends to it, it never replaces it */
private const val BASE_APPLICATION_ID = "com.aliothmoon.maafw"

/**
 * A profile's app.id becomes package segments, so it takes package rules rather than free text
 * Rejecting the rest here beats finding out from a manifest merger error or, worse, an installed
 * package under a name nobody meant to publish
 */
private val APP_ID_PATTERN = Regex("""[a-z][a-z0-9_]*(\.[a-z][a-z0-9_]*)*""")
private val FULL_APPLICATION_ID_PATTERN = Regex("""[a-z][a-z0-9_]*(\.[a-z][a-z0-9_]*)+""")

/**
 * A separate package on purpose: the benchmarks run `pm clear` to measure a first launch, which
 * would otherwise wipe the configurations of the build the developer is actually using
 */
internal const val BENCHMARK_APP_ID_SUFFIX = ".benchmark"
private val AGENT_ABI_REV_REGEX = Regex("""PETIT_ABI_LAYOUT_REV=(\d+)""")

/**
 * 从 `agent/CMakeLists.txt` 文本解析唯一的 `PETIT_ABI_LAYOUT_REV` 注入 BuildConfig，供 H1 轻量热更新包校验
 * `min_agent_abi_rev` 兼容性。若文件存在但出现缺失或多个冲突值则立即阻断构建。
 */
internal fun resolveAgentAbiLayoutRevFromContent(content: String?, sourceLabel: String): Long {
    if (content == null) return 0L
    val values = AGENT_ABI_REV_REGEX.findAll(content).map { it.groupValues[1] }.toSet()
    if (values.isEmpty()) {
        throw org.gradle.api.GradleException("Missing PETIT_ABI_LAYOUT_REV definition in $sourceLabel")
    }
    if (values.size > 1) {
        throw org.gradle.api.GradleException("Inconsistent PETIT_ABI_LAYOUT_REV values in $sourceLabel: $values")
    }
    return values.single().toLong()
}

internal fun resolveAgentAbiLayoutRev(cmakeListsFile: File): Long {
    if (!cmakeListsFile.isFile) return 0L
    return resolveAgentAbiLayoutRevFromContent(
        cmakeListsFile.readText(Charsets.UTF_8),
        cmakeListsFile.absolutePath,
    )
}

/** What the app's updater matches release assets against, see AndroidAbi.fromPackageAbi */
internal const val UNIVERSAL_PACKAGE_ABI = "universal"

/** 外壳实际打进 APK 的语言资源集合（含简体、繁体与英文），裁掉三方依赖带入的其余语言资源 */
internal val SHIPPED_LOCALE_FILTERS = listOf("zh", "zh-rCN", "zh-rTW", "en")

/** One ABI names its own package; several make a universal one */
internal fun packageAbi(abis: List<String>): String = abis.singleOrNull() ?: UNIVERSAL_PACKAGE_ABI

/** Resource name the profile icon lands under, kept apart from the checked-in ic_launcher */
private const val PROFILE_ICON_NAME = "ic_profile_launcher"

/** Single source for both :app and :macrobenchmark, which has to name the same package */
internal fun Project.maafwApplicationId(): String {
    val profile = buildProfile()
    profile.applicationId?.let { return it.requireFullApplicationId() }
    return profile.appId?.let { "$BASE_APPLICATION_ID.${it.requireAppId()}" } ?: BASE_APPLICATION_ID
}

/** Android decodes neither ico nor svg, a profile pointing at one is a mistake worth failing on */
private val ICON_EXTENSIONS = setOf("png", "webp")

/**
 * The whole shell around the app module: SDK baseline, git version, packaging, signing, build types
 * The module script keeps only what this app is: namespace, native, buildFeatures
 * Identity (applicationId, launcher label and icon) comes from the build profile, see [BuildProfile]
 */
class AndroidApplicationConventionPlugin : Plugin<Project> {
    override fun apply(target: Project) {
        with(target) {
            pluginManager.apply("com.android.application")

            val android = extensions.getByType<ApplicationExtension>()
            configureAndroidCommon(android)

            val profile = buildProfile()
            val icon = profile.appIcon?.also { configureProfileIcon(it) }

            android.defaultConfig {
                applicationId = maafwApplicationId()
                targetSdk = TARGET_SDK
                versionCode = gitVersionCode()
                val pinnedVersionName = textSetting("build.versionName", "BUILD_VERSION_NAME")
                versionName = pinnedVersionName ?: gitVersionName()

                // Empty string is the "nothing to show" signal, rendered app-side as a missing row
                buildConfigField(
                    "String",
                    "MAFW_PROJECT_VERSION",
                    "\"" + (pinnedVersionName ?: gitParentVersionName()) + "\"",
                )
                buildConfigField("String", "MAFW_APP_VERSION", "\"" + gitOwnVersionName() + "\"")
                // The benchmark build types start from here; debug and release set their own below
                buildConfigField("String", "MAFW_PACKAGE_ABI", "\"$UNIVERSAL_PACKAGE_ABI\"")
                buildConfigField("String", "MAFW_FRAMEWORK_VERSION", "\"" + maaFrameworkVersion() + "\"")
                buildConfigField(
                    "String",
                    "MAFW_MIRRORCHYAN_RID",
                    "\"" + profile.mirrorchyanRid.orEmpty() + "\"",
                )
                buildConfigField("String[]", "MAFW_PI_LOG_INCLUDE", profile.piLogInclude.toJavaStringArray())
                // Empty array = the app's built-in presets
                buildConfigField(
                    "String[]",
                    "MAFW_RESOLUTION_PRESETS",
                    profile.resolutionPresets.map { it.encode() }.toJavaStringArray(),
                )
                buildConfigField("boolean", "MAFW_FOREGROUND_ALLOWED", profile.foregroundAllowed.toString())
                buildConfigField("String", "MAFW_INFERENCE_BACKEND", "\"${profile.inferenceBackend}\"")
                val agentCmakeFile = rootProject.layout.projectDirectory.file("agent/CMakeLists.txt")
                val agentAbiLayoutRev = resolveAgentAbiLayoutRevFromContent(
                    content = providers.fileContents(agentCmakeFile).asText.orNull,
                    sourceLabel = agentCmakeFile.asFile.absolutePath,
                )
                buildConfigField(
                    "long",
                    "PETIT_AGENT_ABI_LAYOUT_REV",
                    "${agentAbiLayoutRev}L",
                )

                // Placeholders rather than resValue: with no profile the value stays a resource
                // reference and the checked-in label and icon keep working untouched
                manifestPlaceholders["appLabel"] = profile.appLabel ?: "@string/app_name"
                manifestPlaceholders["appIcon"] =
                    if (icon != null) "@mipmap/$PROFILE_ICON_NAME" else "@mipmap/ic_launcher"
                manifestPlaceholders["appRoundIcon"] =
                    if (icon != null) "@mipmap/$PROFILE_ICON_NAME" else "@mipmap/ic_launcher_round"

                testInstrumentationRunner = "androidx.test.runner.AndroidJUnitRunner"
            }

            android.androidResources {
                // 外壳支持简中、繁中与英文（对齐 values-zh-rTW/strings.xml），裁掉依赖带入的多余语言资源
                localeFilters += SHIPPED_LOCALE_FILTERS
            }

            android.packaging {
                dex {
                    // 压缩 APK 内 classes*.dex 以显著减小分发包体，不影响 16KB 页对齐与运行逻辑
                    useLegacyPackaging = true
                }
                jniLibs {
                    useLegacyPackaging = true
                }
                resources {
                    pickFirsts += setOf(
                        "META-INF/LICENSE.md",
                        "META-INF/NOTICE.md",
                    )
                }
            }

            // Without a keystore the release stays unsigned, so a local build never fails
            // just for missing signing material
            val keystorePath = signingSetting("KEYSTORE_PATH", "KEYSTORE_PATH")
            val releaseSigning = android.signingConfigs.create("release").apply {
                if (keystorePath.isNotEmpty()) {
                    storeFile = file(keystorePath)
                    storePassword = signingSetting("KEYSTORE_PASSWORD", "KEYSTORE_PASSWORD")
                    keyAlias = signingSetting("KEY_ALIAS", "KEY_ALIAS")
                    keyPassword = signingSetting("KEY_PASSWORD", "KEY_PASSWORD")
                }
            }

            val debugAbis = abiSetting("build.debugAbi", fallbackKey = "build.abi")
            val releaseAbis = abiSetting("build.releaseAbi", fallbackKey = "build.abi")
            // IDE runs inject android.injected.build.abi so CMake only builds one ABI, while
            // mergeNativeLibs still carries prebuilt libraries for other ABIs
            val injectedAbi = providers.gradleProperty("android.injected.build.abi").orNull?.trim().orEmpty()

            extensions.configure<ApplicationAndroidComponentsExtension> {
                onVariants { variant ->
                    // Set here rather than as an applicationIdSuffix on the build type: the
                    // baselineprofile plugin passes its own action to buildTypes.create, which
                    // runs after configureEach and drops the suffix again. Without this the
                    // generation build installs over whatever the developer has on the device
                    val generated = variant.buildType.orEmpty().let {
                        it.startsWith("nonMinified") || it.startsWith("benchmarkRelease")
                    }
                    if (generated) {
                        variant.applicationId.set(maafwApplicationId() + BENCHMARK_APP_ID_SUFFIX)
                    }
                    // Debug / nonMinified / benchmark do not produce OBFUSCATION_MAPPING_FILE.
                    // Wiring the task there leaves mapping unconfigured and configure fails.
                    if (variant.name == "release") {
                        val verify = tasks.register<VerifyR8KeepsTask>("verifyReleaseR8Keeps") {
                            mapping.set(
                                variant.artifacts.get(SingleArtifact.OBFUSCATION_MAPPING_FILE),
                            )
                            criticalClasses.set(R8_CRITICAL_CLASSES)
                        }
                        tasks.matching { it.name == "assembleRelease" }
                            .configureEach { finalizedBy(verify) }
                    }
                    val variantName = variant.name.replaceFirstChar { it.uppercase() }
                    val isDebug = variant.buildType == "debug"
                    val variantAbis = if (isDebug) debugAbis else releaseAbis
                    if (injectedAbi.isEmpty() && "arm64-v8a" in variantAbis && "x86_64" in variantAbis) {
                        val mergeTaskName = "merge${variantName}NativeLibs"
                        val verifyAbiTask = tasks.register<VerifyDualAbiNativeLibCountTask>(
                            "verify${variantName}DualAbiNativeLibCount",
                        ) {
                            description = "Ensure x86_64 has at least as many .so files as arm64-v8a"
                            group = "verification"
                            dependsOn(mergeTaskName)
                            strict.set(!isDebug)
                            abiSetting.set(if (isDebug) "build.debugAbi" else "build.releaseAbi")
                            mergedNativeLibsDir.set(
                                layout.buildDirectory.dir(
                                    "intermediates/merged_native_libs/${variant.name}/$mergeTaskName/out",
                                ),
                            )
                            markerFile.set(
                                layout.buildDirectory.file(
                                    "intermediates/abi_lib_count/${variant.name}/verified.txt",
                                ),
                            )
                        }
                        tasks.matching { it.name == mergeTaskName }.configureEach {
                            finalizedBy(verifyAbiTask)
                        }
                        tasks.matching { it.name == "package${variantName}" }.configureEach {
                            dependsOn(verifyAbiTask)
                        }
                    }
                    // The size is what a packaging change is judged by, and otherwise needs a trip
                    // to the outputs directory after every build
                    val apkDir = variant.artifacts.get(SingleArtifact.APK)
                    val apkLoader = variant.artifacts.getBuiltArtifactsLoader()
                    val assembleName = "assemble$variantName"
                    tasks.matching { it.name == assembleName }.configureEach {
                        attachApkSizeLogger(this, apkDir, apkLoader)
                    }
                }
            }

            android.buildTypes {
                getByName("debug") {
                    ndk {
                        abiFilters += debugAbis
                    }
                    buildConfigField("String", "MAFW_PACKAGE_ABI", "\"${packageAbi(debugAbis)}\"")
                }
                getByName("release") {
                    ndk {
                        abiFilters += releaseAbis
                    }
                    buildConfigField("String", "MAFW_PACKAGE_ABI", "\"${packageAbi(releaseAbis)}\"")
                    isMinifyEnabled = true
                    // 与 R8 协同裁剪未引用资源（semi-icons 未用矢量与 AppCompat 冗余 PNG 等）
                    isShrinkResources = true
                    proguardFiles(
                        android.getDefaultProguardFile("proguard-android-optimize.txt"),
                        "proguard-rules.pro",
                    )
                    if (keystorePath.isNotEmpty()) {
                        signingConfig = releaseSigning
                    }
                }
            }

            logger.lifecycle(
                buildSummary(
                    profilePath = resolveProfilePath()?.let { rootProject.file(it).absolutePath },
                    profile = profile,
                    versionName = android.defaultConfig.versionName,
                    versionCode = android.defaultConfig.versionCode,
                    frameworkVersion = maaFrameworkVersion(),
                    debugAbis = debugAbis,
                    releaseAbis = releaseAbis,
                    releaseSigned = keystorePath.isNotEmpty(),
                ),
            )

            // androidx.baselineprofile brings a pair of its own: nonMinifiedRelease to collect
            // the profile from, benchmarkRelease to measure the shipping shape with. A
            // hand-rolled `benchmark` type used to sit alongside doing the latter's job;
            // keeping both multiplied the test module's variants and let an unsuffixed one
            // through, which uninstalled the app on the developer's device
            //
            // By default they keep release's full ABI set: collection needs API 33+ or a rooted adb
            // session, so it often has to run on an emulator, and that one is x86_64. Narrowing
            // build.releaseAbi also narrows these release-derived variants to the shipping shape.
            // configureEach rather than getByName - they do not exist yet when this runs
            android.buildTypes.configureEach {
                if (!name.startsWith("nonMinified") && !name.startsWith("benchmarkRelease")) {
                    return@configureEach
                }
                // Debug signing so they install without release keystore material; profileable
                // so macrobenchmark can attach a tracer to a non-debuggable build.
                // The applicationId suffix is set in onVariants above, not here
                signingConfig = android.signingConfigs.getByName("debug")
                isProfileable = true
            }
        }
    }
}

private fun String.requireAppId(): String {
    require(APP_ID_PATTERN.matches(this)) {
        "app.id must be lowercase package segments such as m9a or maa.end, got \"$this\""
    }
    return this
}

private fun String.requireFullApplicationId(): String {
    require(FULL_APPLICATION_ID_PATTERN.matches(this)) {
        "app.applicationId must be a valid multi-segment lowercase package name, got \"$this\""
    }
    return this
}

/** 独立挂载 APK 体积日志，确保 doLast 不捕获 [Project] 或插件实例以兼容配置缓存。 */
private fun attachApkSizeLogger(
    task: Task,
    apkDir: Provider<Directory>,
    apkLoader: BuiltArtifactsLoader,
) {
    task.doLast {
        apkLoader.load(apkDir.get())?.elements?.forEach { apk ->
            val file = File(apk.outputFile)
            logger.lifecycle("APK ${file.name}  ${file.length().toSizeText()}  ${file.absolutePath}")
        }
    }
}

/**
 * 将 profile 启动图标与启动页覆盖资源生成至独立输出目录，通过 AGP `addGeneratedSourceDirectory` 挂载，
 * 避免配置期目录创建与 `doLast` 捕获 [Project]。
 */
abstract class GenerateProfileResTask : DefaultTask() {
    @get:InputFile
    @get:PathSensitive(PathSensitivity.NAME_ONLY)
    abstract val iconFile: RegularFileProperty

    @get:OutputDirectory
    abstract val outputDir: DirectoryProperty

    @TaskAction
    fun generate() {
        val icon = iconFile.get().asFile
        val extension = icon.extension.lowercase()
        val root = outputDir.get().asFile
        root.deleteRecursively()

        val iconDst = File(root, "mipmap-xxxhdpi/$PROFILE_ICON_NAME.$extension")
        iconDst.parentFile.mkdirs()
        icon.copyTo(iconDst, overwrite = true)

        // SplashScreen always circle-masks the icon. Inset so the full bitmap sits
        // inside that circle; transparent pixels then show colorBackground, not black
        val splashIconXml = File(root, "drawable/ic_profile_splash.xml")
        splashIconXml.parentFile.mkdirs()
        splashIconXml.writeText(
            """
            <layer-list xmlns:android="http://schemas.android.com/apk/res/android">
                <item
                    android:bottom="48dp"
                    android:left="48dp"
                    android:right="48dp"
                    android:top="48dp">
                    <bitmap
                        android:gravity="fill"
                        android:src="@mipmap/$PROFILE_ICON_NAME" />
                </item>
            </layer-list>
            """.trimIndent() + "\n",
            Charsets.UTF_8,
        )

        val splashThemeXml = File(root, "values/profile_splash.xml")
        splashThemeXml.parentFile.mkdirs()
        splashThemeXml.writeText(
            """
            <resources>
                <style name="Theme.MaaFwApp.Starting" parent="Theme.SplashScreen">
                    <item name="windowSplashScreenBackground">?android:attr/colorBackground</item>
                    <item name="windowSplashScreenAnimatedIcon">@drawable/ic_profile_splash</item>
                    <item name="postSplashScreenTheme">@style/Theme.MaaFwApp</item>
                </style>
            </resources>
            """.trimIndent() + "\n",
            Charsets.UTF_8,
        )
    }
}

/**
 * Drops the profile icon into a generated res tree as a single xxxhdpi bitmap
 * One density only, so launchers on API 26+ show the bitmap unmasked instead of an adaptive icon;
 * shipping a full adaptive set would mean the profile carrying foreground, background and densities
 */
private fun Project.configureProfileIcon(icon: File) {
    val extension = icon.extension.lowercase()
    require(extension in ICON_EXTENSIONS) {
        "app.icon must be one of $ICON_EXTENSIONS, got .$extension (${icon.absolutePath})"
    }

    extensions.configure<ApplicationAndroidComponentsExtension> {
        onVariants { variant ->
            val variantName = variant.name.replaceFirstChar { it.uppercase() }
            val generateRes = tasks.register<GenerateProfileResTask>("generate${variantName}ProfileRes") {
                group = "build"
                description = "Generate profile launcher icon and splash theme override for ${variant.name}"
                iconFile.set(icon)
            }
            variant.sources.res?.addGeneratedSourceDirectory(
                generateRes,
                GenerateProfileResTask::outputDir,
            )
        }
    }
}
