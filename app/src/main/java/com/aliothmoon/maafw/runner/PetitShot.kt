package com.aliothmoon.maafw.runner

import io.github.huanxin886.petitmeow.core.json.AppJson
import java.util.Locale
import kotlinx.serialization.json.JsonObject
import kotlinx.serialization.json.contentOrNull
import kotlinx.serialization.json.jsonObject
import kotlinx.serialization.json.jsonPrimitive

/** 运行期脱敏截图采集请求的 stdout 前缀；与 `@@PETIT:METRIC@@` 同级，都是机器协议 */
const val PETIT_SHOT_PREFIX = "@@PETIT:SHOT@@"

/**
 * 运行期脱敏截图覆盖的 13 类规范事件（与 C++ `petit::RuntimeShotKind` 一一对应）：
 * 1. `stuck`（任务卡住 / 障碍受阻）
 * 2. `fishing`（钓鱼 / 咬钩，兼容历史 `bite` 事件名）
 * 3. `fish`（鱼影）
 * 4. `cast`（抛竿）
 * 5. `turnaround`（掉头）
 * 6. `pier_bypass`（过桥 / 绕码头）
 * 7. `white_line`（白线巡路）
 * 8. `inland_seg`（内陆分割）
 * 9. `coastal_seg`（海岸分割）
 * 10. `beachcombing`（赶海识别）
 * 11. `woodcut`（砍树识别）
 * 12. `backpack`（背包与花卉识别）
 * 13. `hud`（HUD 图标与界面态识别）
 */
enum class RuntimeShotCategory(val wireName: String) {
    STUCK("stuck"),
    FISHING("fishing"),
    FISH("fish"),
    CAST("cast"),
    TURNAROUND("turnaround"),
    PIER_BYPASS("pier_bypass"),
    WHITE_LINE("white_line"),
    INLAND_SEG("inland_seg"),
    COASTAL_SEG("coastal_seg"),
    BEACHCOMBING("beachcombing"),
    WOODCUT("woodcut"),
    BACKPACK("backpack"),
    HUD("hud"),
    ;

    companion object {
        fun fromRawEvent(raw: String?): RuntimeShotCategory? {
            val key = raw?.trim()?.lowercase(Locale.ROOT)?.takeIf { it.isNotEmpty() } ?: return null
            return when (key) {
                "stuck", "stall", "route_stall", "boulder" -> STUCK
                "fishing", "bite" -> FISHING
                "fish", "fish_shadow", "shadow" -> FISH
                "cast", "cast_rod" -> CAST
                "turnaround", "turn_around", "u_turn" -> TURNAROUND
                "pier_bypass", "pier", "bridge", "bridge_bypass" -> PIER_BYPASS
                "white_line", "whiteline" -> WHITE_LINE
                "inland_seg", "inland_seg_v7" -> INLAND_SEG
                "coastal_seg", "beach_seg" -> COASTAL_SEG
                "beachcombing", "beachcombing_det", "beachcombing_det_crop" -> BEACHCOMBING
                "woodcut", "chop_tile_seg", "chop_viewgen_seg" -> WOODCUT
                "backpack", "backpack_item", "flower_dock" -> BACKPACK
                "hud", "hud_icon_tiny" -> HUD
                else -> null
            }
        }
    }
}

/**
 * agent 在判据成立时发出的一次采样请求
 *
 * 只携带「为什么截」：真正截帧、双 ROI UID 涂黑、压缩、配额淘汰与单图直传都在 app 侧统一管控。
 *
 * @param event 规范化后的事件大类（13 类之一），同时作为存储子目录名
 * @param stage 事件内的细分阶段（如 `reel_no_progress`、`ring`、`inland_180`、`bypass_enter`、`route_lost`）
 * @param tag 节流键：支持结构化标签 `model:<model_id>|reason:<hard|uniform|route_lost>`，同一 `event+tag` 在窗口内只留一帧
 * @param meta 判决依据（置信度、停滞时长等），落盘及入包前均做本地脱敏
 * @param category 映射后的 13 类枚举；直接构造自定义测试事件时可为 null
 */
data class PetitShot(
    val event: String,
    val stage: String,
    val tag: String,
    val meta: JsonObject? = null,
    val category: RuntimeShotCategory? = RuntimeShotCategory.fromRawEvent(event),
)

private val SHOT_JSON = AppJson.Lenient

/** 前缀后必须跟空白才算采集行，避免 `@@PETIT:SHOT@@X` 这类畸形行被误认 */
fun isPetitShotLine(line: String): Boolean {
    if (!line.startsWith(PETIT_SHOT_PREFIX)) return false
    if (line.length == PETIT_SHOT_PREFIX.length) return true
    return line[PETIT_SHOT_PREFIX.length].isWhitespace()
}

/**
 * 解析并规范化 `@@PETIT:SHOT@@ <json>` 协议行：
 * 仅放行 13 类白名单运行期场景（含历史别名如 `bite` -> `fishing`、`bridge` -> `pier_bypass`、`flower_dock` -> `backpack`、`hud_icon_tiny` -> `hud`），
 * 未知或畸形事件直接忽略，防止噪声事件污染采集包。
 */
fun parsePetitShotLine(line: String): PetitShot? {
    if (!isPetitShotLine(line)) return null
    val raw = line.substring(PETIT_SHOT_PREFIX.length).trim()
    if (raw.isEmpty()) return null
    // agent 侧 json_lite 已是严格输出，但 stdout 会被截断/混杂，这里不能假设一定合法
    val obj = runCatching { SHOT_JSON.parseToJsonElement(raw).jsonObject }.getOrNull() ?: return null
    val rawEvent = obj["event"]?.jsonPrimitive?.contentOrNull?.trim()
    val category = RuntimeShotCategory.fromRawEvent(rawEvent) ?: return null
    val stage = obj["stage"]?.jsonPrimitive?.contentOrNull?.trim().orEmpty()
        .ifEmpty {
            if (rawEvent.equals("bite", ignoreCase = true)) "bite" else category.wireName
        }
    val tag = obj["tag"]?.jsonPrimitive?.contentOrNull?.trim()?.takeIf { it.isNotBlank() }
        ?: stage.ifBlank { category.wireName }
    return PetitShot(
        event = category.wireName,
        stage = stage,
        tag = tag,
        meta = obj["meta"] as? JsonObject,
        category = category,
    )
}
