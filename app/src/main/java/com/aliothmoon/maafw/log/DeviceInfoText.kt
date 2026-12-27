package com.aliothmoon.maafw.log

import java.time.ZonedDateTime
import java.time.format.DateTimeFormatter
import java.util.Locale

internal const val UNKNOWN = "unknown"

/** 日志导出时的设备快照；字段先采集成字符串，渲染保持纯函数便于单测 */
data class DeviceInfo(
    val exportTime: ZonedDateTime,
    val applicationId: String,
    val versionName: String,
    val versionCode: Long,
    val buildType: String,
    val appVersion: String,
    val frameworkVersion: String,
    val inferenceBackend: String = "onnx",
    val runtimeInferenceEp: String? = null,
    val experimentalMobileModels: Boolean? = null,
    val device: String,
    val android: String,
    val securityPatch: String,
    val abi: String,
    val screen: String,
    val memory: String,
    val externalDir: String = UNKNOWN,
    val storage: String,
    val internalStorage: String = UNKNOWN,
    val batteryOptimization: String,
    val exactAlarm: String,
    val selinux: String,
    val battery: String? = null,
    val thermal: String? = null,
    val appLogDropped: Long? = null,
)

object DeviceInfoText {

    private val TIME_FORMAT = DateTimeFormatter.ofPattern("yyyy-MM-dd HH:mm:ss.SSS (Z)", Locale.US)

    fun render(info: DeviceInfo): String = buildString {
        val line = "=".repeat(60)
        append(line).append('\n')
        append("=== MaaFwApp Device & App Info ===\n")
        append("Export Time : ").append(info.exportTime.format(TIME_FORMAT)).append('\n')
        append("App         : ").append(info.applicationId).append('\n')
        append("Version     : ").append(info.versionName)
            .append(" (").append(info.versionCode).append(") ")
            .append(info.buildType).append('\n')
        append("MaaFwApp    : ").append(info.appVersion).append('\n')
        append("Framework   : ").append(info.frameworkVersion.ifEmpty { UNKNOWN }).append('\n')
        // 明确区分编译期打包后端与运行期用户推理配置，防止把 onnx 构建误读为运行时未使用 ncnn/mobile_exp
        append("Build Inference: ").append(info.inferenceBackend.ifEmpty { UNKNOWN }).append('\n')
        val runtimeInferenceParts = buildList(2) {
            info.runtimeInferenceEp?.trim()?.takeIf(String::isNotEmpty)?.let { add("inferenceEp=$it") }
            info.experimentalMobileModels?.let { add("mobileExp=$it") }
        }
        if (runtimeInferenceParts.isNotEmpty()) {
            append("Runtime Infer  : ").append(runtimeInferenceParts.joinToString(", ")).append('\n')
        }
        append("Device      : ").append(info.device).append('\n')
        append("Android     : ").append(info.android).append('\n')
        append("Security    : ").append(info.securityPatch).append('\n')
        append("ABI         : ").append(info.abi).append('\n')
        append("--- Device ---\n")
        append("Screen      : ").append(info.screen).append('\n')
        append("RAM         : ").append(info.memory).append('\n')
        append("ExternalDir : ").append(info.externalDir).append('\n')
        append("Storage     : ").append(info.storage).append('\n')
        append("Internal    : ").append(info.internalStorage).append('\n')
        append("Battery Opt : ").append(info.batteryOptimization).append('\n')
        append("Exact Alarm : ").append(info.exactAlarm).append('\n')
        append("SELinux     : ").append(info.selinux).append('\n')
        // 新指标严格追加在 SELinux 之后，保持既有头部行号（含 lines()[2] Export Time）稳定
        info.battery?.takeIf(String::isNotBlank)?.let {
            append("Battery     : ").append(it).append('\n')
        }
        info.thermal?.takeIf(String::isNotBlank)?.let {
            append("Thermal     : ").append(it).append('\n')
        }
        info.appLogDropped?.let { dropped ->
            append("Log Dropped : ").append(dropped.coerceAtLeast(0L)).append('\n')
        }
        append(line).append('\n')
    }
}
