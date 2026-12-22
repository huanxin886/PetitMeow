package io.github.huanxin886.petitmeow.core.json

import kotlinx.serialization.json.Json

/**
 * 全仓统一的不可变、线程安全 [Json] 标准预设。
 *
 * - [Lenient]：读容错标准预设（忽略未知键、宽松解析、将未知/非法枚举值回落到默认值）。
 * - [DefaultEncoded]：在 [Lenient] 基础上开启 `encodeDefaults = true`，适用于账本/线协议默认值显式落盘。
 * - [Pretty]：在 [DefaultEncoded] 基础上开启 `prettyPrint = true`，适用于配置导出、备份与人类可读文件。
 * - [Strict]：严格解析预设（显式关闭 `ignoreUnknownKeys` / `isLenient` / `coerceInputValues`），
 *   仅用于自定义序列、步法编解码与强 Schema 校验边界。
 */
object AppJson {
    val Lenient: Json = Json {
        ignoreUnknownKeys = true
        isLenient = true
        coerceInputValues = true
    }

    val DefaultEncoded: Json = Json {
        ignoreUnknownKeys = true
        isLenient = true
        coerceInputValues = true
        encodeDefaults = true
    }

    val Pretty: Json = Json {
        ignoreUnknownKeys = true
        isLenient = true
        coerceInputValues = true
        encodeDefaults = true
        prettyPrint = true
    }

    val Strict: Json = Json {
        ignoreUnknownKeys = false
        isLenient = false
        coerceInputValues = false
    }
}
