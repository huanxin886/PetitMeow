package com.aliothmoon.maafw.runner

import kotlinx.serialization.json.Json
import kotlinx.serialization.json.JsonObject
import kotlinx.serialization.json.contentOrNull
import kotlinx.serialization.json.jsonObject
import kotlinx.serialization.json.jsonPrimitive

/** 训练数据采集请求的 stdout 前缀；与 `@@PETIT:METRIC@@` 同级，都是机器协议 */
const val PETIT_SHOT_PREFIX = "@@PETIT:SHOT@@"

/**
 * agent 在判据成立时发出的一次采样请求
 *
 * 只携带「为什么截」：真正截帧、遮 UID、压缩、落盘都在 app 侧——
 * 仓库里没有 PNG 编码器，而且节流与容量配额必须集中管理才不会写爆磁盘。
 *
 * @param event 事件大类（stuck / fish / boulder / bite / cast），同时是子目录名
 * @param stage 事件内的细分阶段（reel_no_progress、boulder_3d ……）
 * @param tag 节流键：同一 `event+tag` 在窗口内只留一帧
 * @param meta 判决依据（置信度、停滞时长等），原样写进数据集元数据
 */
data class PetitShot(
    val event: String,
    val stage: String,
    val tag: String,
    val meta: JsonObject? = null,
)

private val SHOT_JSON = Json {
    ignoreUnknownKeys = true
    isLenient = true
}

/** 前缀后必须跟空白才算采集行，避免 `@@PETIT:SHOT@@X` 这类畸形行被误认 */
fun isPetitShotLine(line: String): Boolean {
    if (!line.startsWith(PETIT_SHOT_PREFIX)) return false
    if (line.length == PETIT_SHOT_PREFIX.length) return true
    return line[PETIT_SHOT_PREFIX.length].isWhitespace()
}

fun parsePetitShotLine(line: String): PetitShot? {
    if (!isPetitShotLine(line)) return null
    val raw = line.substring(PETIT_SHOT_PREFIX.length).trim()
    if (raw.isEmpty()) return null
    // agent 侧 json_lite 已是严格输出，但 stdout 会被截断/混杂，这里不能假设一定合法
    val obj = runCatching { SHOT_JSON.parseToJsonElement(raw).jsonObject }.getOrNull() ?: return null
    val event = obj["event"]?.jsonPrimitive?.contentOrNull?.trim()
    if (event.isNullOrEmpty()) return null
    return PetitShot(
        event = event,
        stage = obj["stage"]?.jsonPrimitive?.contentOrNull.orEmpty(),
        tag = obj["tag"]?.jsonPrimitive?.contentOrNull?.takeIf { it.isNotBlank() } ?: event,
        meta = obj["meta"] as? JsonObject,
    )
}
