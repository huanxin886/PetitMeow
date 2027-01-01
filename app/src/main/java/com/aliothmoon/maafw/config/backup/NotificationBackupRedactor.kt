package com.aliothmoon.maafw.config.backup

import kotlinx.serialization.json.JsonArray
import kotlinx.serialization.json.JsonElement
import kotlinx.serialization.json.JsonObject
import kotlinx.serialization.json.JsonPrimitive
import kotlinx.serialization.json.booleanOrNull

/** 备份脱敏投影结果：返回脱敏后的不可变 JSON 节点及被移除的字段/条目总数。 */
data class RedactionResult<out T : JsonElement>(
    val value: T,
    val removedCount: Int,
)

/**
 * 外部通知渠道与投递偏好的正向白名单备份脱敏器（对齐上游 MaaPetit PR #1759）。
 *
 * 设计约束：
 * - 渠道对象仅保留正向白名单内的非敏感元数据与已认证的 `enc:v2:` / 本地 `enc:v1:` 密文信封；
 *   标识符（`appId`、`userOpenid`、`group`、`name`）与未知/未来渠道字段一律裁掉，防止明文泄漏。
 * - 任意渠道只要被裁掉了非空字段或 Telegram 的 `messageThreadId`（哪怕是空串），
 *   一律强制置为 `"enabled": false`（即使原对象缺少 `enabled` 字段），防止恢复后误发或扩大接收范围。
 * - 投递偏好仅在 `externalNotification.delivery` 作用域内按强类型白名单投影，不触碰外部同名字段。
 * - 运行时会话适配器（如 `WeChatClawBot`、`clawbotLive`、`clawbotOffline`、`systemNotification`）
 *   不属于持久化渠道，绝不放行任何密文信封。
 */
object NotificationBackupRedactor {

    const val SEALED_PREFIX: String = "enc:v2:"

    /** 本地 `CredentialCipher.PREFIX_V1` 密文信封前缀。 */
    private const val LOCAL_SEALED_PREFIX: String = "enc:v1:"

    private const val KIND_CUSTOM_WEBHOOK = "customWebhook"
    private const val KIND_QQ_BOT = "qqBot"
    private const val KIND_SERVER_CHAN_MAX = "serverChanMax"
    private const val KIND_TELEGRAM = "telegram"
    private const val KIND_BARK = "bark"

    /**
     * 全局敏感字段名集合（对齐上游 `channel_fields::SECRET_FIELDS` 并覆盖本地渠道凭据字段；
     * 刻意不纳入泛化 `"key"`，避免误伤非凭据 JSON 结构）。
     */
    val SECRET_FIELDS: Set<String> = setOf(
        "url",
        "headers",
        "body",
        "appSecret",
        "sendKey",
        "botToken",
        "chatId",
        "messageThreadId",
        "deviceKey",
        "accessToken",
        "secret",
        "password",
        "token",
    )

    /** 上游 `channel_fields::DELIVERY_FIELDS` 的投递偏好白名单键集合。 */
    val DELIVERY_FIELDS: Set<String> = setOf(
        "enable",
        "sendWhenComplete",
        "sendWhenError",
        "sendWhenStopped",
        "sendOnRadiantCatch",
        "radiantWhale",
        "detailLevel",
        "includeFishingStats",
        "botCommands",
        "botControl",
    )

    private val ALLOWED_QQ_BOT_FORMATS: Set<String> = setOf("plain", "markdown")

    private val ALLOWED_BARK_LEVELS: Set<String> = setOf(
        "",
        "active",
        "timeSensitive",
        "passive",
        "critical",
    )

    private val ALLOWED_DETAIL_LEVELS: Set<String> = setOf("compact", "detailed")

    /**
     * 本地 `NotificationProviderCatalog` 渠道 ID 到上游规范渠道类型的别名映射；
     * 其余本地持久化渠道保持原 ID，运行时适配器（如 `WeChatClawBot`）不纳入持久化渠道表。
     */
    private val LOCAL_TO_CANONICAL_KIND: Map<String, String> = mapOf(
        "CustomWebhook" to KIND_CUSTOM_WEBHOOK,
        "QQBot" to KIND_QQ_BOT,
        "ServerChan" to KIND_SERVER_CHAN_MAX,
        "Telegram" to KIND_TELEGRAM,
        "Bark" to KIND_BARK,
    )

    /**
     * 已知持久化渠道类型与其允许以 `enc:v2:` 信封保留在本地备份中的密钥字段集合。
     *
     * 上游 5 类与 `channel_fields.rs` 中 `SECRET_FIELDS ∩ fields.editable` 完全一致；
     * 其余 8 类对应本地 `NotificationProviderCatalog` 中的持久化渠道（排除运行时会话 `WeChatClawBot`），
     * 仅放行真正属于密钥的字段，绝不放行账号/群组/接收者等标识符字段。
     */
    private val CHANNEL_SEALED_SECRET_FIELDS: Map<String, Set<String>> = mapOf(
        KIND_CUSTOM_WEBHOOK to setOf("url", "headers", "body"),
        KIND_QQ_BOT to setOf("appSecret"),
        KIND_SERVER_CHAN_MAX to setOf("sendKey"),
        KIND_TELEGRAM to setOf("botToken", "chatId", "messageThreadId"),
        KIND_BARK to setOf("deviceKey"),
        "Discord" to setOf("botToken"),
        "Discord Webhook" to setOf("url"),
        "DingTalk" to setOf("accessToken", "secret"),
        "KOOK" to setOf("botToken"),
        "SMTP" to setOf("password"),
        "Qmsg" to setOf("key"),
        "QmsgV3" to setOf("key"),
        "Gotify" to setOf("token"),
    )

    private val CREDENTIAL_KEYS: Set<String> = setOf(
        "cdk",
        "cdkencrypted",
        "cdklast4",
        "cdkconfigured",
        "githubpat",
        "githubpatencrypted",
        "githubpatlast4",
        "githubpatconfigured",
        // 本地扁平 NotificationSettings 敏感凭据键（规范化后全小写无分隔符）
        "qmsgkey",
        "qmsgv3key",
        "serverchansendkey",
        "discordbottoken",
        "discordwebhookurl",
        "smtppassword",
        "barksendkey",
        "telegrambottoken",
        "telegramchatid",
        "telegramtopicid",
        "dingtalkaccesstoken",
        "dingtalksecret",
        "kookbottoken",
        "gotifytoken",
        "customwebhookurl",
        "customwebhookheaders",
        "customwebhookbody",
        // 聚合站发布与归属令牌（无论明文或密文均禁止随配置备份导出）
        "ownertoken",
        "ownertokens",
        "ownertokensbychannel",
        "clienttoken",
        "authorclienttoken",
        "likertoken",
        "sealedclienttoken",
        "sealedtoken",
        "aggregatorclienttoken",
        "aggregatorownertokens",
    )

    /**
     * 判断渠道的明文字段是否允许保留在备份中（强类型正向白名单）。
     *
     * 仅允许字符串型 `id`/`type`、布尔型 `enabled`、QQ Bot 的 `format`（`plain`/`markdown`）
     * 以及 Bark 的 `level`（`""`/`active`/`timeSensitive`/`passive`/`critical`）。
     */
    fun backupAllowedPlain(channelType: String, key: String, value: JsonElement): Boolean {
        val canonical = canonicalChannelKind(channelType)
        return when (key) {
            "id", "type" -> value.isJsonString()
            "enabled" -> value.isJsonBoolean()
            "format" -> canonical == KIND_QQ_BOT && value.asJsonStringOrNull()?.let { it in ALLOWED_QQ_BOT_FORMATS } == true
            "level" -> canonical == KIND_BARK && value.asJsonStringOrNull()?.let { it in ALLOWED_BARK_LEVELS } == true
            else -> false
        }
    }

    /**
     * 判断 `key` 是否属于已知持久化渠道 `channelType` 的受保护密钥字段，
     * 从而允许其经过认证的 `enc:v2:` / 本地 `enc:v1:` 密文信封留在本地备份中供本机回滚。
     */
    fun backupAllowedSealed(channelType: String, key: String): Boolean {
        val canonical = canonicalChannelKind(channelType)
        val allowedFields = CHANNEL_SEALED_SECRET_FIELDS[canonical] ?: return false
        return key in allowedFields
    }

    /**
     * 对单个通知渠道对象执行正向白名单投影。
     *
     * 凡被移除的字段非空字符串，或属于 Telegram 的 `messageThreadId`（即使为空串，
     * 避免丢失话题后误投整群），均会无条件写入 `"enabled": false`。
     */
    fun scrubNotificationChannel(obj: JsonObject): RedactionResult<JsonObject> {
        val kind = obj["type"]?.asJsonStringOrNull().orEmpty()
        val isTelegram = canonicalChannelKind(kind) == KIND_TELEGRAM
        var removed = 0
        var strippedSensitive = false
        val kept = LinkedHashMap<String, JsonElement>(obj.size + 1)

        for ((key, child) in obj) {
            if (backupAllowedPlain(kind, key, child)) {
                kept[key] = child
                continue
            }
            val text = child.asJsonStringOrNull()
            if (text != null && isSealedEnvelope(text) && backupAllowedSealed(kind, key)) {
                kept[key] = child
                continue
            }
            removed += 1
            val emptyString = text != null && text.isEmpty()
            if (!emptyString || (isTelegram && key == "messageThreadId")) {
                strippedSensitive = true
            }
        }

        if (strippedSensitive) {
            kept["enabled"] = JsonPrimitive(false)
        }
        return RedactionResult(JsonObject(kept), removed)
    }

    /**
     * 对 `externalNotification.delivery` 执行正向强类型白名单投影：
     * 仅保留合法枚举的 `detailLevel`、布尔型 `qqCommands` 与 `DELIVERY_FIELDS` 中的布尔字段。
     */
    fun scrubNotificationDelivery(obj: JsonObject): RedactionResult<JsonObject> {
        var removed = 0
        val kept = LinkedHashMap<String, JsonElement>(obj.size)

        for ((key, value) in obj) {
            val allowed = when (key) {
                "detailLevel" -> value.asJsonStringOrNull()?.let { it in ALLOWED_DETAIL_LEVELS } == true
                "qqCommands" -> value.isJsonBoolean()
                else -> value.isJsonBoolean() && key in DELIVERY_FIELDS
            }
            if (allowed) {
                kept[key] = value
            } else {
                removed += 1
            }
        }
        return RedactionResult(JsonObject(kept), removed)
    }

    /**
     * 清理整棵配置 JSON 树中的凭据与外部通知敏感字段。
     *
     * 渠道与投递偏好的白名单投影严格限定在 `externalNotification.{configs, delivery}`
     * 以及根节点本身就是已知持久化渠道对象的场景，不误伤外部无关的 `delivery` / `configs` 字段。
     */
    fun stripCredentialFields(root: JsonElement): RedactionResult<JsonElement> {
        val afterLegacy = removeLegacyWebhooks(root)
        val afterScrub = scrubFields(afterLegacy.value, parent = "", notificationField = false)
        return RedactionResult(
            value = afterScrub.value,
            removedCount = afterLegacy.removedCount + afterScrub.removedCount,
        )
    }

    /** 移除已退役的 `settings.runResultWebhook` 与 `legacyWebhook` 渠道；清空渠道时自动停用投递开关。 */
    internal fun removeLegacyWebhooks(root: JsonElement): RedactionResult<JsonElement> {
        val rootObj = root as? JsonObject ?: return RedactionResult(root, 0)
        val settings = rootObj["settings"] as? JsonObject ?: return RedactionResult(root, 0)

        var removed = 0
        var settingsMutated = false
        val nextSettings = LinkedHashMap<String, JsonElement>(settings.size)
        for ((key, value) in settings) {
            if (key == "runResultWebhook") {
                removed += 1
                settingsMutated = true
            } else {
                nextSettings[key] = value
            }
        }

        val notification = nextSettings["externalNotification"] as? JsonObject
        val channels = notification?.get("configs") as? JsonArray
        if (notification != null && channels != null) {
            val filtered = channels.filterNot { channel ->
                (channel as? JsonObject)?.get("type")?.asJsonStringOrNull() == "legacyWebhook"
            }
            val droppedChannels = channels.size - filtered.size
            removed += droppedChannels

            val disableDelivery = removed > 0 && filtered.isEmpty()
            val delivery = notification["delivery"] as? JsonObject
            if (droppedChannels > 0 || (disableDelivery && delivery != null)) {
                val nextNotification = LinkedHashMap(notification)
                if (droppedChannels > 0) {
                    nextNotification["configs"] = JsonArray(filtered)
                }
                if (disableDelivery && delivery != null) {
                    val nextDelivery = LinkedHashMap(delivery)
                    nextDelivery["enable"] = JsonPrimitive(false)
                    nextNotification["delivery"] = JsonObject(nextDelivery)
                }
                nextSettings["externalNotification"] = JsonObject(nextNotification)
                settingsMutated = true
            }
        }

        if (!settingsMutated) return RedactionResult(root, removed)
        val nextRoot = LinkedHashMap(rootObj)
        nextRoot["settings"] = JsonObject(nextSettings)
        return RedactionResult(JsonObject(nextRoot), removed)
    }

    private fun scrubFields(
        value: JsonElement,
        parent: String,
        notificationField: Boolean,
    ): RedactionResult<JsonElement> = when (value) {
        is JsonObject -> {
            val isScopedChannel = notificationField && parent == "configs"
            val isRootKnownChannel = parent.isEmpty() &&
                value["type"]?.asJsonStringOrNull()?.let(::isKnownChannelKind) == true
            when {
                isScopedChannel || isRootKnownChannel -> scrubNotificationChannel(value)
                notificationField && parent == "delivery" -> scrubNotificationDelivery(value)
                else -> {
                    var removed = 0
                    val kept = LinkedHashMap<String, JsonElement>(value.size)
                    val childIsNotificationField = parent == "externalNotification"

                    for ((key, child) in value) {
                        val str = child.asJsonStringOrNull()
                        val text = str.orEmpty()
                        val emptyString = str != null && str.isEmpty()
                        val sensitive = parent == "encryptedValues" ||
                            key == "args" ||
                            (key in SECRET_FIELDS && (key != "url" || parent != "proxy" || '@' in text))
                        if (key == "runResultWebhook" ||
                            isCredentialKey(key) ||
                            (sensitive && !emptyString && !isSealedEnvelope(text))
                        ) {
                            removed += 1
                        } else {
                            val scrubbed = scrubFields(child, parent = key, notificationField = childIsNotificationField)
                            removed += scrubbed.removedCount
                            kept[key] = scrubbed.value
                        }
                    }
                    RedactionResult(JsonObject(kept), removed)
                }
            }
        }

        is JsonArray -> {
            var removed = 0
            val items = ArrayList<JsonElement>(value.size)
            for (item in value) {
                val scrubbed = scrubFields(item, parent = parent, notificationField = notificationField)
                removed += scrubbed.removedCount
                items += scrubbed.value
            }
            RedactionResult(JsonArray(items), removed)
        }

        else -> RedactionResult(value, 0)
    }

    private fun isSealedEnvelope(text: String): Boolean =
        text.startsWith(SEALED_PREFIX) || text.startsWith(LOCAL_SEALED_PREFIX)

    private fun canonicalChannelKind(channelType: String): String =
        LOCAL_TO_CANONICAL_KIND[channelType] ?: channelType

    private fun isKnownChannelKind(channelType: String): Boolean =
        canonicalChannelKind(channelType) in CHANNEL_SEALED_SECRET_FIELDS

    private fun isCredentialKey(key: String): Boolean {
        val normalized = buildString(key.length) {
            for (ch in key) {
                if (ch in '0'..'9' || ch in 'a'..'z') {
                    append(ch)
                } else if (ch in 'A'..'Z') {
                    append(ch + ('a' - 'A'))
                }
            }
        }
        return normalized in CREDENTIAL_KEYS
    }

    /** 仅当节点本身是 JSON 字符串字面量时返回 true，排除数字/布尔/null 的文本化误判。 */
    private fun JsonElement.isJsonString(): Boolean =
        this is JsonPrimitive && isString

    private fun JsonElement.asJsonStringOrNull(): String? =
        (this as? JsonPrimitive)?.takeIf { it.isString }?.content

    /** 仅当节点本身是 JSON 布尔字面量时返回 true，拒绝 `"true"` / `"false"` 字符串绕过类型校验。 */
    private fun JsonElement.isJsonBoolean(): Boolean =
        this is JsonPrimitive && !isString && booleanOrNull != null
}
