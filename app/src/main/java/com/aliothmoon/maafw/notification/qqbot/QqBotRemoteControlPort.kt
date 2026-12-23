package com.aliothmoon.maafw.notification.qqbot

import com.aliothmoon.maafw.bot.BotControlPort
import com.aliothmoon.maafw.bot.BotControlResult
import com.aliothmoon.maafw.bot.BotFlowSnapshot
import com.aliothmoon.maafw.bot.BotProfileItem
import com.aliothmoon.maafw.bot.BotTaskItem
import com.aliothmoon.maafw.bot.DefaultBotControlPort
import com.aliothmoon.maafw.bot.NoOpBotControlPort

/** Phase U4 兼容别名：权威实现已抽离至独立 `com.aliothmoon.maafw.bot` 分层。 */
typealias QqBotProfileItem = BotProfileItem
typealias QqBotTaskItem = BotTaskItem
typealias QqBotFlowSnapshot = BotFlowSnapshot
typealias QqBotControlResult = BotControlResult
typealias QqBotRemoteControlPort = BotControlPort
typealias NoOpQqBotRemoteControlPort = NoOpBotControlPort
typealias DefaultQqBotRemoteControlPort = DefaultBotControlPort
