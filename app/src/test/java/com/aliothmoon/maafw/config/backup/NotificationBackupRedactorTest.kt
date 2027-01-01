package com.aliothmoon.maafw.config.backup

import kotlinx.serialization.json.JsonNull
import kotlinx.serialization.json.JsonPrimitive
import kotlinx.serialization.json.addJsonObject
import kotlinx.serialization.json.buildJsonObject
import kotlinx.serialization.json.jsonArray
import kotlinx.serialization.json.jsonObject
import kotlinx.serialization.json.put
import kotlinx.serialization.json.putJsonArray
import kotlinx.serialization.json.putJsonObject
import org.junit.Assert.assertEquals
import org.junit.Assert.assertFalse
import org.junit.Assert.assertNull
import org.junit.Assert.assertTrue
import org.junit.Test

/** 覆盖上游 MaaPetit PR #1759 的通知备份正向白名单投影、作用域隔离与脱敏自动停用契约。 */
class NotificationBackupRedactorTest {

    @Test
    fun delivery_projection_is_scoped_and_typed() {
        val input = buildJsonObject {
            putJsonObject("delivery") {
                put("keep", 1)
            }
            putJsonArray("configs") {
                addJsonObject {
                    put("keep", 1)
                }
            }
            putJsonObject("externalNotification") {
                putJsonObject("delivery") {
                    putJsonObject("qqCommands") {
                        put("token", "test-token")
                    }
                    put("detailLevel", "test-secret")
                    put("enable", true)
                    put("sendWhenComplete", "true")
                    put("sendWhenError", false)
                    put("botControl", true)
                }
            }
        }

        val result = NotificationBackupRedactor.stripCredentialFields(input)
        val root = result.value.jsonObject
        val serialized = root.toString()

        assertEquals(3, result.removedCount)
        assertFalse("leaked delivery qqCommands token", serialized.contains("test-token"))
        assertFalse("leaked delivery detailLevel secret", serialized.contains("test-secret"))
        assertEquals(JsonPrimitive(1), root["delivery"]?.jsonObject?.get("keep"))
        assertEquals(JsonPrimitive(1), root["configs"]?.jsonArray?.get(0)?.jsonObject?.get("keep"))
        assertEquals(
            buildJsonObject {
                put("enable", true)
                put("sendWhenError", false)
                put("botControl", true)
            },
            root["externalNotification"]?.jsonObject?.get("delivery"),
        )
    }

    @Test
    fun legacy_webhook_without_enabled_is_disabled_when_redaction_strips_fields() {
        val input = buildJsonObject {
            putJsonObject("settings") {
                putJsonObject("externalNotification") {
                    putJsonArray("configs") {
                        addJsonObject {
                            put("type", "customWebhook")
                            put("url", "enc:v2:opaque-secret")
                            put("headers", "private-header")
                        }
                    }
                }
            }
        }

        val result = NotificationBackupRedactor.stripCredentialFields(input)
        val channel = result.value.jsonObject["settings"]
            ?.jsonObject?.get("externalNotification")
            ?.jsonObject?.get("configs")
            ?.jsonArray?.get(0)
            ?.jsonObject

        assertEquals(1, result.removedCount)
        assertEquals(
            buildJsonObject {
                put("type", "customWebhook")
                put("url", "enc:v2:opaque-secret")
                put("enabled", false)
            },
            channel,
        )
        assertNull(channel?.get("headers"))
        assertFalse(result.value.toString().contains("private-header"))
    }

    @Test
    fun backup_redaction_projects_unknown_and_known_channels_by_whitelist() {
        val input = buildJsonObject {
            put("version", "1.0")
            putJsonArray("instances") {}
            putJsonObject("settings") {
                putJsonObject("externalNotification") {
                    putJsonObject("delivery") {
                        put("enable", true)
                        put("sendWhenComplete", true)
                        put("detailLevel", "detailed")
                        put("qqCommands", false)
                        put("futureSecret", "plain-delivery-secret")
                    }
                    putJsonArray("configs") {
                        addJsonObject {
                            put("id", "future-1")
                            put("type", "future")
                            put("enabled", true)
                            put("token", "plain-future-token")
                            put("apiKey", "plain-api-key")
                            put("sealed", "enc:v2:opaque-future")
                        }
                        addJsonObject {
                            put("id", "qq-1")
                            put("type", "qqBot")
                            put("name", "My QQ")
                            put("enabled", true)
                            put("format", "markdown")
                            put("appId", "102938475")
                            put("appSecret", "enc:v2:qq-secret")
                            put("userOpenid", "OPENID_PRIVATE_123")
                        }
                        addJsonObject {
                            put("id", "bk-1")
                            put("type", "bark")
                            put("name", "Phone")
                            put("enabled", true)
                            put("deviceKey", "enc:v2:bark-key")
                            put("group", "PrivateGroup")
                            put("level", "timeSensitive")
                        }
                        addJsonObject {
                            put("id", "wh-1")
                            put("type", "customWebhook")
                            put("enabled", true)
                            put("url", "enc:v2:wh-url")
                            put("headers", "enc:v2:wh-headers")
                            put("body", "enc:v2:wh-body")
                        }
                        addJsonObject {
                            put("id", "tg-empty-topic")
                            put("type", "telegram")
                            put("enabled", true)
                            put("botToken", "enc:v2:tg-token")
                            put("chatId", "enc:v2:tg-chat")
                            put("messageThreadId", "")
                        }
                        addJsonObject {
                            put("id", "tg-sealed-topic")
                            put("type", "telegram")
                            put("enabled", true)
                            put("botToken", "enc:v2:tg-token")
                            put("chatId", "enc:v2:tg-chat")
                            put("messageThreadId", "enc:v2:tg-topic")
                        }
                    }
                }
            }
        }

        val result = NotificationBackupRedactor.stripCredentialFields(input)
        assertEquals(10, result.removedCount)

        val serialized = result.value.toString()
        val forbidden = listOf(
            "plain-delivery-secret",
            "plain-future-token",
            "plain-api-key",
            "opaque-future",
            "My QQ",
            "102938475",
            "OPENID_PRIVATE_123",
            "Phone",
            "PrivateGroup",
        )
        for (secret in forbidden) {
            assertFalse("leaked: $secret", serialized.contains(secret))
        }

        val externalNotification = result.value.jsonObject["settings"]
            ?.jsonObject?.get("externalNotification")
            ?.jsonObject
        val configs = externalNotification?.get("configs")?.jsonArray

        assertEquals(
            buildJsonObject {
                put("id", "future-1")
                put("type", "future")
                put("enabled", false)
            },
            configs?.get(0),
        )
        assertEquals(
            buildJsonObject {
                put("id", "qq-1")
                put("type", "qqBot")
                put("enabled", false)
                put("format", "markdown")
                put("appSecret", "enc:v2:qq-secret")
            },
            configs?.get(1),
        )
        assertEquals(
            buildJsonObject {
                put("id", "bk-1")
                put("type", "bark")
                put("enabled", false)
                put("deviceKey", "enc:v2:bark-key")
                put("level", "timeSensitive")
            },
            configs?.get(2),
        )
        // 未被修改的密文 Webhook 保持 enabled=true 及全部本地 enc:v2 信封
        assertEquals(
            buildJsonObject {
                put("id", "wh-1")
                put("type", "customWebhook")
                put("enabled", true)
                put("url", "enc:v2:wh-url")
                put("headers", "enc:v2:wh-headers")
                put("body", "enc:v2:wh-body")
            },
            configs?.get(3),
        )
        // Telegram 即使 messageThreadId 为空串，被移除后也必须强制 enabled=false，防止恢复后扩大投递范围
        assertEquals(
            buildJsonObject {
                put("id", "tg-empty-topic")
                put("type", "telegram")
                put("enabled", false)
                put("botToken", "enc:v2:tg-token")
                put("chatId", "enc:v2:tg-chat")
            },
            configs?.get(4),
        )
        // 全密文 Telegram 话题配置保持 enabled=true
        assertEquals(
            buildJsonObject {
                put("id", "tg-sealed-topic")
                put("type", "telegram")
                put("enabled", true)
                put("botToken", "enc:v2:tg-token")
                put("chatId", "enc:v2:tg-chat")
                put("messageThreadId", "enc:v2:tg-topic")
            },
            configs?.get(5),
        )
        assertEquals(
            buildJsonObject {
                put("enable", true)
                put("sendWhenComplete", true)
                put("detailLevel", "detailed")
                put("qqCommands", false)
            },
            externalNotification?.get("delivery"),
        )
    }

    @Test
    fun plain_and_sealed_allowlists_enforce_strict_types_and_channel_boundaries() {
        assertTrue(NotificationBackupRedactor.backupAllowedPlain("future", "id", JsonPrimitive("ch-1")))
        assertFalse(NotificationBackupRedactor.backupAllowedPlain("future", "id", JsonPrimitive(123)))
        assertTrue(NotificationBackupRedactor.backupAllowedPlain("future", "enabled", JsonPrimitive(true)))
        assertFalse(NotificationBackupRedactor.backupAllowedPlain("future", "enabled", JsonPrimitive("true")))
        assertFalse(NotificationBackupRedactor.backupAllowedPlain("future", "enabled", JsonNull))

        assertTrue(NotificationBackupRedactor.backupAllowedPlain("qqBot", "format", JsonPrimitive("plain")))
        assertTrue(NotificationBackupRedactor.backupAllowedPlain("QQBot", "format", JsonPrimitive("markdown")))
        assertFalse(NotificationBackupRedactor.backupAllowedPlain("qqBot", "format", JsonPrimitive("html")))
        assertFalse(NotificationBackupRedactor.backupAllowedPlain("customWebhook", "format", JsonPrimitive("plain")))

        for (level in listOf("", "active", "timeSensitive", "passive", "critical")) {
            assertTrue(NotificationBackupRedactor.backupAllowedPlain("bark", "level", JsonPrimitive(level)))
            assertTrue(NotificationBackupRedactor.backupAllowedPlain("Bark", "level", JsonPrimitive(level)))
        }
        assertFalse(NotificationBackupRedactor.backupAllowedPlain("bark", "level", JsonPrimitive("urgent")))
        assertFalse(NotificationBackupRedactor.backupAllowedPlain("qqBot", "level", JsonPrimitive("active")))

        // 跨渠道密钥隔离与运行时适配器拒绝
        assertTrue(NotificationBackupRedactor.backupAllowedSealed("customWebhook", "url"))
        assertTrue(NotificationBackupRedactor.backupAllowedSealed("CustomWebhook", "headers"))
        assertTrue(NotificationBackupRedactor.backupAllowedSealed("serverChanMax", "sendKey"))
        assertTrue(NotificationBackupRedactor.backupAllowedSealed("ServerChan", "sendKey"))
        assertTrue(NotificationBackupRedactor.backupAllowedSealed("telegram", "messageThreadId"))
        assertTrue(NotificationBackupRedactor.backupAllowedSealed("Telegram", "botToken"))
        assertTrue(NotificationBackupRedactor.backupAllowedSealed("Discord", "botToken"))
        assertTrue(NotificationBackupRedactor.backupAllowedSealed("DingTalk", "secret"))

        assertFalse(NotificationBackupRedactor.backupAllowedSealed("qqBot", "appId"))
        assertFalse(NotificationBackupRedactor.backupAllowedSealed("qqBot", "userOpenid"))
        assertFalse(NotificationBackupRedactor.backupAllowedSealed("qqBot", "url"))
        assertFalse(NotificationBackupRedactor.backupAllowedSealed("bark", "group"))
        assertFalse(NotificationBackupRedactor.backupAllowedSealed("Discord", "userId"))
        for (runtimeOrUnknown in listOf("future", "systemNotification", "clawbotLive", "clawbotOffline", "WeChatClawBot")) {
            assertFalse(NotificationBackupRedactor.backupAllowedSealed(runtimeOrUnknown, "token"))
            assertFalse(NotificationBackupRedactor.backupAllowedSealed(runtimeOrUnknown, "botToken"))
            assertFalse(NotificationBackupRedactor.backupAllowedSealed(runtimeOrUnknown, "url"))
        }
    }

    @Test
    fun empty_non_topic_string_does_not_disable_channel_and_root_channel_is_scrubbed() {
        val barkWithEmptyGroup = buildJsonObject {
            put("id", "bk-2")
            put("type", "bark")
            put("enabled", true)
            put("deviceKey", "enc:v2:opaque-secret")
            put("group", "")
            put("level", "")
        }

        val barkResult = NotificationBackupRedactor.scrubNotificationChannel(barkWithEmptyGroup)
        assertEquals(1, barkResult.removedCount)
        assertEquals(
            buildJsonObject {
                put("id", "bk-2")
                put("type", "bark")
                put("enabled", true)
                put("deviceKey", "enc:v2:opaque-secret")
                put("level", "")
            },
            barkResult.value,
        )

        val rootWebhook = buildJsonObject {
            put("type", "customWebhook")
            put("url", "enc:v2:opaque-secret")
            put("headers", "test-token")
        }
        val rootResult = NotificationBackupRedactor.stripCredentialFields(rootWebhook)
        assertEquals(1, rootResult.removedCount)
        assertEquals(
            buildJsonObject {
                put("type", "customWebhook")
                put("url", "enc:v2:opaque-secret")
                put("enabled", false)
            },
            rootResult.value,
        )
    }

    @Test
    fun legacy_webhooks_credentials_and_proxy_url_credentials_are_stripped() {
        val input = buildJsonObject {
            putJsonObject("settings") {
                put("runResultWebhook", "https://example.invalid/legacy")
                put("cdk", "test-cdk")
                put("cdk_last4", "9999")
                put("githubPatConfigured", true)
                putJsonObject("proxy") {
                    put("url", "http://proxy.invalid:7890")
                }
                putJsonObject("externalNotification") {
                    putJsonObject("delivery") {
                        put("enable", true)
                    }
                    putJsonArray("configs") {
                        addJsonObject {
                            put("type", "legacyWebhook")
                            put("url", "https://example.invalid/old")
                        }
                    }
                }
            }
            putJsonObject("proxy") {
                put("url", "http://demo-user:demo-pass@proxy.invalid:7890")
            }
        }

        val result = NotificationBackupRedactor.stripCredentialFields(input)
        val root = result.value.jsonObject
        val settings = requireNotNull(root["settings"]?.jsonObject)
        val serialized = root.toString()

        assertEquals(6, result.removedCount)
        assertFalse(serialized.contains("test-cdk"))
        assertFalse(serialized.contains("9999"))
        assertFalse(serialized.contains("demo-user:demo-pass"))
        assertFalse(serialized.contains("legacyWebhook"))
        assertNull(settings["runResultWebhook"])
        assertNull(settings["cdk"])
        assertNull(settings["cdk_last4"])
        assertNull(settings["githubPatConfigured"])
        assertEquals(JsonPrimitive("http://proxy.invalid:7890"), settings["proxy"]?.jsonObject?.get("url"))
        assertNull(root["proxy"]?.jsonObject?.get("url"))
        assertEquals(
            JsonPrimitive(false),
            settings["externalNotification"]?.jsonObject?.get("delivery")?.jsonObject?.get("enable"),
        )
        assertTrue(
            settings["externalNotification"]?.jsonObject?.get("configs")?.jsonArray?.isEmpty() == true,
        )
    }

    @Test
    fun recursive_secret_fields_and_flat_notification_settings_keys_are_stripped() {
        val input = buildJsonObject {
            putJsonObject("misc") {
                put("accessToken", "plain-access-token")
                put("secret", "plain-secret-val")
                put("password", "plain-password-val")
                put("token", "plain-token-val")
                // 泛化 "key" 不在全局 SECRET_FIELDS 中，避免破坏无关业务 JSON 结构
                put("key", "keep-generic-key")
                put("label", "keep-label")
            }
            putJsonObject("notificationSettings") {
                put("sendOnComplete", "true")
                put("brandPrefix", "PetitMeow")
                put("qmsgKey", "plain-qmsg-key")
                put("qmsgV3Key", "plain-qmsg-v3-key")
                put("serverChanSendKey", "plain-sc-key")
                put("discordBotToken", "plain-discord-token")
                put("discordWebhookUrl", "https://discord.invalid/hook")
                put("smtpPassword", "plain-smtp-pass")
                put("barkSendKey", "plain-bark-key")
                put("telegramBotToken", "plain-tg-token")
                put("telegramChatId", "plain-tg-chat")
                put("telegramTopicId", "plain-tg-topic")
                put("dingTalkAccessToken", "enc:v1:sealed-dingtalk-token")
                put("dingTalkSecret", "plain-dingtalk-secret")
                put("kookBotToken", "plain-kook-token")
                put("gotifyToken", "enc:v1:sealed-gotify-token")
                put("customWebhookUrl", "https://hook.invalid/custom")
                put("customWebhookHeaders", "Authorization: Bearer raw")
                put("customWebhookBody", "{\"secret\":\"raw\"}")
                put("smtp_password", "plain-snake-smtp-pass")
            }
        }

        val result = NotificationBackupRedactor.stripCredentialFields(input)
        val root = result.value.jsonObject
        val serialized = root.toString()

        assertEquals(4 + 18, result.removedCount)
        val forbidden = listOf(
            "plain-access-token",
            "plain-secret-val",
            "plain-password-val",
            "plain-token-val",
            "plain-qmsg-key",
            "plain-qmsg-v3-key",
            "plain-sc-key",
            "plain-discord-token",
            "discord.invalid",
            "plain-smtp-pass",
            "plain-bark-key",
            "plain-tg-token",
            "plain-tg-chat",
            "plain-tg-topic",
            "sealed-dingtalk-token",
            "plain-dingtalk-secret",
            "plain-kook-token",
            "sealed-gotify-token",
            "hook.invalid",
            "Authorization: Bearer raw",
            "plain-snake-smtp-pass",
        )
        for (secret in forbidden) {
            assertFalse("leaked: $secret", serialized.contains(secret))
        }

        assertEquals(
            buildJsonObject {
                put("key", "keep-generic-key")
                put("label", "keep-label")
            },
            root["misc"],
        )
        assertEquals(
            buildJsonObject {
                put("sendOnComplete", "true")
                put("brandPrefix", "PetitMeow")
            },
            root["notificationSettings"],
        )
    }

    @Test
    fun local_enc_v1_envelopes_are_preserved_only_on_allowed_provider_fields() {
        assertEquals("enc:v2:", NotificationBackupRedactor.SEALED_PREFIX)

        val input = buildJsonObject {
            putJsonObject("settings") {
                putJsonObject("externalNotification") {
                    putJsonArray("configs") {
                        addJsonObject {
                            put("id", "dt-v1-ok")
                            put("type", "DingTalk")
                            put("enabled", true)
                            put("accessToken", "enc:v1:dt-access-cipher")
                            put("secret", "enc:v1:dt-secret-cipher")
                        }
                        addJsonObject {
                            put("id", "smtp-v1-mixed")
                            put("type", "SMTP")
                            put("enabled", true)
                            put("password", "enc:v1:smtp-pass-cipher")
                            put("user", "enc:v1:disallowed-user-cipher")
                        }
                        addJsonObject {
                            put("id", "qmsg-v1-ok")
                            put("type", "Qmsg")
                            put("enabled", true)
                            put("key", "enc:v1:qmsg-key-cipher")
                        }
                        addJsonObject {
                            put("id", "gotify-plain")
                            put("type", "Gotify")
                            put("enabled", true)
                            put("token", "plain-gotify-token")
                        }
                        addJsonObject {
                            put("id", "wechat-runtime")
                            put("type", "WeChatClawBot")
                            put("enabled", true)
                            put("token", "enc:v1:runtime-clawbot-token")
                        }
                    }
                }
            }
        }

        val result = NotificationBackupRedactor.stripCredentialFields(input)
        val configs = result.value.jsonObject["settings"]
            ?.jsonObject?.get("externalNotification")
            ?.jsonObject?.get("configs")
            ?.jsonArray
        val serialized = result.value.toString()

        assertEquals(3, result.removedCount)
        assertFalse(serialized.contains("disallowed-user-cipher"))
        assertFalse(serialized.contains("plain-gotify-token"))
        assertFalse(serialized.contains("runtime-clawbot-token"))

        assertEquals(
            buildJsonObject {
                put("id", "dt-v1-ok")
                put("type", "DingTalk")
                put("enabled", true)
                put("accessToken", "enc:v1:dt-access-cipher")
                put("secret", "enc:v1:dt-secret-cipher")
            },
            configs?.get(0),
        )
        assertEquals(
            buildJsonObject {
                put("id", "smtp-v1-mixed")
                put("type", "SMTP")
                put("enabled", false)
                put("password", "enc:v1:smtp-pass-cipher")
            },
            configs?.get(1),
        )
        assertEquals(
            buildJsonObject {
                put("id", "qmsg-v1-ok")
                put("type", "Qmsg")
                put("enabled", true)
                put("key", "enc:v1:qmsg-key-cipher")
            },
            configs?.get(2),
        )
        assertEquals(
            buildJsonObject {
                put("id", "gotify-plain")
                put("type", "Gotify")
                put("enabled", false)
            },
            configs?.get(3),
        )
        assertEquals(
            buildJsonObject {
                put("id", "wechat-runtime")
                put("type", "WeChatClawBot")
                put("enabled", false)
            },
            configs?.get(4),
        )
    }
}
