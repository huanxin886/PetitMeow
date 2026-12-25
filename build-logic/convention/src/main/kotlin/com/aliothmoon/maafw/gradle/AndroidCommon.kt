package com.aliothmoon.maafw.gradle

import com.android.build.api.dsl.CommonExtension
import org.gradle.api.JavaVersion
import org.gradle.api.Project
import org.gradle.api.tasks.testing.Test
import org.gradle.kotlin.dsl.configure
import org.gradle.kotlin.dsl.withType
import org.jetbrains.kotlin.gradle.dsl.JvmTarget
import org.jetbrains.kotlin.gradle.dsl.KotlinAndroidProjectExtension

/** One SDK / JVM baseline for the whole repo: changing it here moves every module */
internal const val COMPILE_SDK = 37
internal const val TARGET_SDK = 36
internal const val MIN_SDK = 28

internal val JAVA_VERSION = JavaVersion.VERSION_17
internal val JVM_TARGET = JvmTarget.JVM_17

internal const val TEST_MAX_PARALLEL_FORKS_PROPERTY = "petit.testMaxParallelForks"

/**
 * 独立承载纯 JVM 并发度计算，避免单测触发 `AndroidCommonKt.<clinit>` 加载 `compileOnly` 的 KGP `JvmTarget`。
 */
internal object UnitTestParallelism {
    /**
     * 计算 JVM 单元测试并发进程数：支持 `-Ppetit.testMaxParallelForks=<N>` 显式覆盖；
     * 默认按可用逻辑核数的一半并钳位在 [2, 8]，兼顾 2–4 核 CI 稳定性与高核数开发机吞吐，
     * 同时避免 10+ 进程在宿主机高负载下争抢真实 IO 协程线程导致时序抖动。
     */
    fun resolveMaxParallelForks(
        availableProcessors: Int,
        overrideRaw: String?,
    ): Int {
        val trimmed = overrideRaw?.trim()
        if (!trimmed.isNullOrEmpty()) {
            val parsed = trimmed.toIntOrNull()
            require(parsed != null && parsed >= 1) {
                "$TEST_MAX_PARALLEL_FORKS_PROPERTY must be a positive integer, got: '$overrideRaw'"
            }
            return parsed
        }
        return (availableProcessors / 2).coerceIn(2, 8)
    }
}

/**
 * AGP 9's CommonExtension only exposes getters, no lambda-shaped DSL methods, so assign properties here
 * The kotlin extension comes from AGP 9's built-in Kotlin support and is still KGP's type
 */
internal fun Project.configureAndroidCommon(extension: CommonExtension) {
    extension.compileSdk = COMPILE_SDK
    extension.defaultConfig.minSdk = MIN_SDK
    extension.compileOptions.sourceCompatibility = JAVA_VERSION
    extension.compileOptions.targetCompatibility = JAVA_VERSION

    // Unset = AGP's default NDK, which is what CI uses. A machine that keeps a different NDK
    // pins it here; ndk.dir alone fails because AGP checks it against this version
    textSetting("build.ndkVersion", "BUILD_NDK_VERSION")?.let { extension.ndkVersion = it }

    // Without this an android.os.Trace section anywhere under test blows up with "not mocked".
    // The alternative is stubbing the platform per test, which buys nothing: the tests that care
    // about platform behaviour are instrumented ones anyway
    extension.testOptions.unitTests.isReturnDefaultValues = true

    // 纯 JVM 单测（无 Robolectric）按类级多进程隔离并行，既规避 MockK mockkObject 静态状态竞争，
    // 又避免单进程串行瓶颈；每个任务使用独立 java.io.tmpdir 避免与其他模块或 worktree 冲突。
    val testMaxParallelForks = UnitTestParallelism.resolveMaxParallelForks(
        availableProcessors = Runtime.getRuntime().availableProcessors(),
        overrideRaw = providers.gradleProperty(TEST_MAX_PARALLEL_FORKS_PROPERTY).orNull,
    )
    tasks.withType<Test>().configureEach {
        maxParallelForks = testMaxParallelForks
        forkEvery = 0
        minHeapSize = "256m"
        maxHeapSize = "1024m"
        // 限制每个并行 TestWorker 的 GC 线程数，避免多进程 × 高核宿主机引发上百 GC 线程抢核拖慢真实 IO 协程调度。
        jvmArgs(
            "-XX:+UseParallelGC",
            "-XX:ParallelGCThreads=2",
        )
        configureIsolatedTmpDir(this, layout.buildDirectory.dir("tmp/$name/java-tmp").get().asFile)
    }

    extensions.configure<KotlinAndroidProjectExtension> {
        compilerOptions {
            jvmTarget.set(JVM_TARGET)
        }
    }
}

/** 独立挂载独立临时目录创建动作，避免 lambda 捕获 [Project] 破坏配置缓存序列化。 */
private fun configureIsolatedTmpDir(task: Test, tmpDir: java.io.File) {
    task.systemProperty("java.io.tmpdir", tmpDir.absolutePath)
    task.doFirst {
        tmpDir.mkdirs()
    }
}
