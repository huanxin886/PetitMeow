package com.aliothmoon.maafw.gradle

import org.gradle.api.Project
import java.io.StringReader
import java.util.Properties

/** Native ABIs the shell and its bundled MaaFramework/agent runtimes support. */
internal val SHIPPED_ABIS = listOf("arm64-v8a", "x86_64")

private const val LOCAL_PROPERTIES_CACHE_KEY = "maafw.localProperties"

/**
 * 通过 Provider API 单次读取并缓存 `local.properties`：
 * 既让配置缓存准确追踪 `local.properties` 变更与增删，又避免单次配置反复读盘。
 */
private fun Project.loadLocalProperties(): Properties {
    val extras = rootProject.extensions.extraProperties
    (extras.properties[LOCAL_PROPERTIES_CACHE_KEY] as? Properties)?.let { return it }

    val props = Properties()
    val text = providers.fileContents(rootProject.layout.projectDirectory.file("local.properties"))
        .asText
        .orNull
    if (text != null) {
        StringReader(text).use { props.load(it) }
    }
    extras.set(LOCAL_PROPERTIES_CACHE_KEY, props)
    return props
}

private fun Project.gradleProp(key: String): String? =
    providers.gradleProperty(key).orNull

private fun Project.envVar(name: String): String? =
    providers.environmentVariable(name).orNull

/**
 * Path switches: local.properties is the developer machine config, the env var is the fallback
 * Blank counts as unset; callers treat that as a soft failure
 */
internal fun Project.pathSetting(key: String, envName: String): String? =
    (gradleProp(key) ?: loadLocalProperties().getProperty(key) ?: envVar(envName))
        ?.takeIf { it.isNotBlank() }

/**
 * Whether to bundle ONNX models into assets/pi.zip (default true).
 * Supports `-PbundleModels=false`, `-Pbuild.bundleModels=false`, `local.properties` `build.bundleModels=false`,
 * or env `BUILD_BUNDLE_MODELS=false`.
 */
internal fun Project.bundleModelsSetting(): Boolean {
    val raw = gradleProp("bundleModels")
        ?: gradleProp("build.bundleModels")
        ?: loadLocalProperties().getProperty("build.bundleModels")
        ?: envVar("BUILD_BUNDLE_MODELS")
        ?: return true
    return raw.trim().lowercase() != "false"
}

/** Text switches use the same precedence as path switches */
internal fun Project.textSetting(key: String, envName: String): String? =
    (loadLocalProperties().getProperty(key) ?: envVar(envName))?.takeIf { it.isNotBlank() }

/**
 * Signing material flips the precedence: a release build injects env vars and a stale
 * local.properties entry must not override them
 */
internal fun Project.signingSetting(envName: String, key: String): String =
    envVar(envName) ?: loadLocalProperties().getProperty(key, "")

/**
 * The MaaFramework release the jniLibs were laid out from, written by setup_maa_framework.py
 * Absent until that script has run here, and the about card hides the row rather than guess
 */
internal fun Project.maaFrameworkVersion(): String =
    providers.fileContents(rootProject.layout.projectDirectory.file(".maafwversion"))
        .asText
        .orNull
        ?.trim()
        .orEmpty()

/** Comma separated list switch: Gradle `-P` property takes precedence over local.properties. */
internal fun Project.listSetting(key: String): List<String> =
    (gradleProp(key)?.takeIf { it.isNotBlank() }
        ?: loadLocalProperties().getProperty(key)
        ?: "").split(',')
        .map(String::trim)
        .filter(String::isNotEmpty)

/**
 * Pure ABI resolver shared by debug/release build types: falls back to [fallback] then [SHIPPED_ABIS],
 * deduplicates, and rejects unsupported ABIs early before packaging an incomplete APK.
 */
internal fun resolveTargetAbis(
    configured: List<String>,
    fallback: List<String> = emptyList(),
    settingName: String,
): List<String> {
    val effective = configured.ifEmpty { fallback }
    if (effective.isEmpty()) return SHIPPED_ABIS

    val unsupported = effective.filterNot(SHIPPED_ABIS::contains).distinct()
    require(unsupported.isEmpty()) {
        "$settingName contains unsupported ABI(s): ${unsupported.joinToString()}; " +
            "supported values are ${SHIPPED_ABIS.joinToString()}"
    }
    return effective.distinct()
}

/**
 * Resolve a build-type ABI setting (falling back to optional [fallbackKey] such as `build.abi`),
 * preserving the historical universal default while rejecting unsupported ABIs.
 */
internal fun Project.abiSetting(key: String, fallbackKey: String? = null): List<String> {
    val configured = listSetting(key)
    val fallback = if (configured.isEmpty() && fallbackKey != null) listSetting(fallbackKey) else emptyList()
    val effectiveName = if (configured.isEmpty() && fallback.isNotEmpty() && fallbackKey != null) fallbackKey else key
    return resolveTargetAbis(configured = configured, fallback = fallback, settingName = effectiveName)
}
