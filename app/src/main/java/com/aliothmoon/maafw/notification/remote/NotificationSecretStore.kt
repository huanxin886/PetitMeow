package com.aliothmoon.maafw.notification.remote

import com.aliothmoon.maafw.bot.InMemoryKeyValueStore as BotInMemoryKeyValueStore
import com.aliothmoon.maafw.bot.KeyValueStore as BotKeyValueStore
import com.aliothmoon.maafw.bot.NotificationSecretStore as BotNotificationSecretStore
import com.aliothmoon.maafw.bot.SharedPrefsKeyValueStore as BotSharedPrefsKeyValueStore

/** Phase U4 兼容别名：通用 Keystore 凭据内核已统一抽离至 `com.aliothmoon.maafw.bot`。 */
typealias KeyValueStore = BotKeyValueStore
typealias SharedPrefsKeyValueStore = BotSharedPrefsKeyValueStore
typealias InMemoryKeyValueStore = BotInMemoryKeyValueStore
typealias NotificationSecretStore = BotNotificationSecretStore
