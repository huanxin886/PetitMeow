package com.aliothmoon.maafw.notification.remote

import com.aliothmoon.maafw.domain.RemoteBackend
import com.aliothmoon.maafw.domain.RunMode
import com.aliothmoon.maafw.notification.NotificationReport
import com.aliothmoon.maafw.notification.NotificationReportStatus
import com.aliothmoon.maafw.notification.NotificationSettings
import com.aliothmoon.maafw.notification.provider.NotificationChannelFormatters
import com.aliothmoon.maafw.notification.provider.NotificationEmailFormatter
import com.aliothmoon.maafw.notification.qqbot.QqBotCommandOutcome
import com.aliothmoon.maafw.notification.qqbot.QqBotControlResult
import com.aliothmoon.maafw.notification.qqbot.QqBotFlowSnapshot
import com.aliothmoon.maafw.notification.qqbot.QqBotProfileItem
import com.aliothmoon.maafw.notification.qqbot.QqBotRemoteControlPort
import com.aliothmoon.maafw.notification.qqbot.QqBotStatusSnapshotProvider
import com.aliothmoon.maafw.notification.qqbot.QqBotTaskItem
import com.aliothmoon.maafw.privileged.PrivilegedServiceState
import com.aliothmoon.maafw.runner.RunnerPhase
import com.aliothmoon.maafw.runner.RunnerState
import io.github.huanxin886.petitmeow.core.logging.AuthoritativeRunSnapshot
import io.github.huanxin886.petitmeow.core.logging.SessionLifecyclePhase
import io.github.huanxin886.petitmeow.core.logging.SessionOutcome
import kotlinx.coroutines.runBlocking
import kotlinx.serialization.json.Json
import kotlinx.serialization.json.jsonArray
import kotlinx.serialization.json.jsonObject
import kotlinx.serialization.json.jsonPrimitive
import org.junit.Assert.assertEquals
import org.junit.Assert.assertFalse
import org.junit.Assert.assertNotNull
import org.junit.Assert.assertNull
import org.junit.Assert.assertTrue
import org.junit.Test
import java.time.ZoneOffset

class RemoteCommandAndChannelsTest {

    private val json = Json { ignoreUnknownKeys = true }

    private class FakeRemoteControlPort(
        var busy: Boolean = false,
    ) : QqBotRemoteControlPort {
        val profiles = mutableListOf(
            QqBotProfileItem(1, "p1", "Coastal Patrol", isSelected = true, isRunning = false, enabledTaskCount = 2, totalTaskCount = 3),
            QqBotProfileItem(2, "p2", "Daily Cooking", isSelected = false, isRunning = false, enabledTaskCount = 1, totalTaskCount = 1),
        )
        val tasksByProfile = mutableMapOf(
            1 to mutableListOf(
                QqBotTaskItem(1, "i1", "PetitCoastalPatrol", "Coastal Fishing", true, "mode=roundtrip"),
                QqBotTaskItem(2, "i2", "PetitAutoCook", "Auto Cook", false, "dish=soup"),
                QqBotTaskItem(3, "i3", "PetitRedeemCodes", "Redeem Codes", true),
            ),
            2 to mutableListOf(
                QqBotTaskItem(1, "i4", "PetitAutoCook", "Auto Cook", true),
            ),
        )
        var mutationCalls = 0
        var lastSingleRunTask: Pair<Int, Int?>? = null

        override suspend fun listProfiles(): List<QqBotProfileItem> = profiles.toList()

        override suspend fun startProfile(oneBasedIndex: Int?): QqBotControlResult {
            mutationCalls++
            if (busy) return QqBotControlResult.AlreadyRunning("Coastal Patrol")
            val idx = oneBasedIndex ?: 1
            val target = profiles.getOrNull(idx - 1) ?: return QqBotControlResult.InvalidIndex(idx, profiles.size)
            return QqBotControlResult.Started(target.name, idx)
        }

        override suspend fun stopCurrentRun(): QqBotControlResult {
            mutationCalls++
            return if (busy) {
                busy = false
                QqBotControlResult.Stopped("Coastal Patrol", "Patrol")
            } else {
                QqBotControlResult.NotRunning
            }
        }

        override suspend fun inspectProfileTasks(oneBasedProfileIndex: Int?): QqBotFlowSnapshot? {
            val idx = oneBasedProfileIndex ?: 1
            val p = profiles.getOrNull(idx - 1) ?: return null
            return QqBotFlowSnapshot(idx, p.profileId, p.name, p.isSelected, busy && p.isSelected, tasksByProfile[idx].orEmpty())
        }

        override suspend fun switchActiveProfile(oneBasedProfileIndex: Int): QqBotControlResult {
            mutationCalls++
            if (busy) return QqBotControlResult.BusyCannotModify("Coastal Patrol")
            val target = profiles.getOrNull(oneBasedProfileIndex - 1)
                ?: return QqBotControlResult.InvalidIndex(oneBasedProfileIndex, profiles.size)
            for (i in profiles.indices) {
                profiles[i] = profiles[i].copy(isSelected = profiles[i].profileId == target.profileId)
            }
            return QqBotControlResult.ProfileSwitched(target.name, oneBasedProfileIndex)
        }

        override suspend fun setTaskEnabled(
            oneBasedTaskIndex: Int,
            enabled: Boolean,
            oneBasedProfileIndex: Int?,
        ): QqBotControlResult {
            mutationCalls++
            if (busy) return QqBotControlResult.BusyCannotModify("Coastal Patrol")
            val pIdx = oneBasedProfileIndex ?: 1
            val tasks = tasksByProfile[pIdx] ?: return QqBotControlResult.InvalidIndex(pIdx, profiles.size)
            val task = tasks.getOrNull(oneBasedTaskIndex - 1)
                ?: return QqBotControlResult.InvalidTaskIndex(oneBasedTaskIndex, tasks.size)
            tasks[oneBasedTaskIndex - 1] = task.copy(enabled = enabled)
            return QqBotControlResult.TaskToggled(profiles[pIdx - 1].name, task.displayName, oneBasedTaskIndex, enabled)
        }

        override suspend fun moveTask(
            fromOneBasedIndex: Int,
            toOneBasedIndex: Int,
            oneBasedProfileIndex: Int?,
        ): QqBotControlResult {
            mutationCalls++
            if (busy) return QqBotControlResult.BusyCannotModify("Coastal Patrol")
            val pIdx = oneBasedProfileIndex ?: 1
            val tasks = tasksByProfile[pIdx] ?: return QqBotControlResult.InvalidIndex(pIdx, profiles.size)
            if (fromOneBasedIndex !in 1..tasks.size) return QqBotControlResult.InvalidTaskIndex(fromOneBasedIndex, tasks.size)
            if (toOneBasedIndex !in 1..tasks.size) return QqBotControlResult.InvalidTaskIndex(toOneBasedIndex, tasks.size)
            val item = tasks.removeAt(fromOneBasedIndex - 1)
            tasks.add(toOneBasedIndex - 1, item)
            return QqBotControlResult.TaskMoved(profiles[pIdx - 1].name, item.displayName, fromOneBasedIndex, toOneBasedIndex)
        }

        override suspend fun runSingleTask(
            oneBasedTaskIndex: Int,
            oneBasedProfileIndex: Int?,
        ): QqBotControlResult {
            mutationCalls++
            if (busy) return QqBotControlResult.AlreadyRunning("Coastal Patrol")
            val pIdx = oneBasedProfileIndex ?: 1
            val tasks = tasksByProfile[pIdx] ?: return QqBotControlResult.InvalidIndex(pIdx, profiles.size)
            val task = tasks.getOrNull(oneBasedTaskIndex - 1)
                ?: return QqBotControlResult.InvalidTaskIndex(oneBasedTaskIndex, tasks.size)
            lastSingleRunTask = oneBasedTaskIndex to oneBasedProfileIndex
            return QqBotControlResult.SingleTaskStarted(profiles[pIdx - 1].name, task.displayName, oneBasedTaskIndex)
        }
    }

    private fun newEngine(port: FakeRemoteControlPort): RemoteCommandEngine {
        val provider = QqBotStatusSnapshotProvider(
            progressSnapshotProvider = {
                AuthoritativeRunSnapshot(
                    appSessionId = "s-test",
                    executionId = if (port.busy) "exec-1" else null,
                    sessionPhase = if (port.busy) SessionLifecyclePhase.RUNNING else SessionLifecyclePhase.IDLE,
                    sessionOutcome = if (port.busy) SessionOutcome.PENDING else SessionOutcome.COMPLETED,
                )
            },
            runnerStateProvider = {
                RunnerState(phase = if (port.busy) RunnerPhase.Running else RunnerPhase.Idle)
            },
            backendProvider = { RemoteBackend.SHIZUKU },
            effectiveRunModeProvider = { RunMode.BACKGROUND },
            privilegedStateProvider = { PrivilegedServiceState.Connected },
        )
        return RemoteCommandEngine(
            statusSnapshotProvider = provider,
            remoteControlPort = port,
            appVersion = "0.3.8-test",
            zoneId = ZoneOffset.UTC,
        )
    }

    @Test
    fun `remote engine handles profiles, flow inspection, switch, toggle, move and single run`() = runBlocking {
        val port = FakeRemoteControlPort()
        val engine = newEngine(port)

        val profilesReply = engine.handle(RemoteCommandRequest("m1", "owner_1", "owner_1", "/\u65B9\u6848"))
        assertNotNull(profilesReply)
        assertEquals(QqBotCommandOutcome.REPLIED_PROFILES, profilesReply!!.outcome)
        assertTrue(profilesReply.plainText.contains("Coastal Patrol"))
        assertTrue(profilesReply.plainText.contains("2/3"))

        val flowReply = engine.handle(RemoteCommandRequest("m2", "owner_1", "owner_1", "/\u4EFB\u52A1\u6D41"))
        assertNotNull(flowReply)
        assertEquals(QqBotCommandOutcome.REPLIED_FLOW, flowReply!!.outcome)
        assertTrue(flowReply.plainText.contains("Coastal Fishing"))
        assertTrue(flowReply.plainText.contains("Auto Cook"))

        val switchReply = engine.handle(RemoteCommandRequest("m3", "owner_1", "owner_1", "/\u5207\u6362\u65B9\u6848 2"))
        assertEquals(QqBotCommandOutcome.REPLIED_SWITCH_PROFILE, switchReply!!.outcome)
        assertEquals(RemoteReplySeverity.SUCCESS, switchReply.severity)
        assertTrue(port.profiles[1].isSelected)

        val enableReply = engine.handle(RemoteCommandRequest("m4", "owner_1", "owner_1", "/\u542F\u7528\u4EFB\u52A1 2 1"))
        assertEquals(QqBotCommandOutcome.REPLIED_TOGGLE_TASK, enableReply!!.outcome)
        assertTrue(port.tasksByProfile[1]!![1].enabled)

        val moveReply = engine.handle(RemoteCommandRequest("m5", "owner_1", "owner_1", "/\u79FB\u52A8\u4EFB\u52A1 3 1 1"))
        assertEquals(QqBotCommandOutcome.REPLIED_MOVE_TASK, moveReply!!.outcome)
        assertEquals("Redeem Codes", port.tasksByProfile[1]!![0].displayName)

        val singleReply = engine.handle(RemoteCommandRequest("m6", "owner_1", "owner_1", "/\u5355\u8DD1\u4EFB\u52A1 2 1"))
        assertEquals(QqBotCommandOutcome.REPLIED_RUN_SINGLE, singleReply!!.outcome)
        assertEquals(2 to 1, port.lastSingleRunTask)
    }

    @Test
    fun `remote engine rejects flow edits while busy and blocks unauthorized or unbound senders`() = runBlocking {
        val port = FakeRemoteControlPort(busy = true)
        val engine = newEngine(port)

        val busySwitch = engine.handle(RemoteCommandRequest("m1", "owner_1", "owner_1", "/switch 2"))
        assertEquals(RemoteReplySeverity.WARNING, busySwitch!!.severity)

        val unauth = engine.handle(RemoteCommandRequest("m2", "intruder", "owner_1", "/disable 1"))
        assertEquals(QqBotCommandOutcome.REPLIED_DENIED_UNAUTHORIZED, unauth!!.outcome)
        assertTrue(unauth.actionRows.isEmpty())

        val unbound = engine.handle(RemoteCommandRequest("m3", "new_user", "", "/flow"))
        assertEquals(QqBotCommandOutcome.REPLIED_DENIED_NOT_CONFIGURED, unbound!!.outcome)
        assertEquals(1, unbound.actionRows.size)
        assertEquals("/info", unbound.actionRows[0][0].command)
        assertFalse(unbound.plainText.contains("Coastal Patrol"))

        val botIgnored = engine.handle(RemoteCommandRequest("m4", "owner_1", "owner_1", "/menu", isBotSender = true))
        assertNull(botIgnored)
    }

    @Test
    fun `telegram discord and kook listeners respect default off and build native payloads`() = runBlocking {
        val defaults = NotificationSettings()
        assertFalse(TelegramCommandListener.shouldListen(defaults))
        assertFalse(DiscordCommandListener.shouldListen(defaults))
        assertFalse(KookCommandListener.shouldListen(defaults))

        assertEquals("/menu", TelegramCommandListener.stripBotMention("/menu@PetitMeowBot"))
        assertTrue(TelegramCommandListener.buildSetMyCommandsJson().contains("\"command\":\"flow\""))

        val port = FakeRemoteControlPort()
        val engine = newEngine(port)
        val menuReply = engine.handle(RemoteCommandRequest("m1", "owner", "owner", "/menu"))!!

        // Telegram HTML + inline_keyboard + expandable blockquote
        val tgJson = json.parseToJsonElement(
            TelegramCommandListener.buildSendMessageJson("12345", null, menuReply),
        ).jsonObject
        assertEquals("HTML", tgJson["parse_mode"]!!.jsonPrimitive.content)
        assertTrue(tgJson["text"]!!.jsonPrimitive.content.contains("<blockquote expandable>"))
        val inlineKb = tgJson["reply_markup"]!!.jsonObject["inline_keyboard"]!!.jsonArray
        assertTrue(inlineKb.isNotEmpty())

        // Discord Rich Embed + ActionRow buttons + zero allowed_mentions
        val dcJson = json.parseToJsonElement(DiscordCommandListener.buildReplyPayloadJson(menuReply)).jsonObject
        assertTrue(dcJson["allowed_mentions"]!!.jsonObject["parse"]!!.jsonArray.isEmpty())
        assertTrue(dcJson["embeds"]!!.jsonArray.isNotEmpty())
        val components = dcJson["components"]!!.jsonArray
        assertTrue(components.isNotEmpty())
        assertEquals("1", components[0].jsonObject["type"]!!.jsonPrimitive.content)
        val cbJson = json.parseToJsonElement(DiscordCommandListener.buildInteractionCallbackJson(menuReply)).jsonObject
        assertEquals("4", cbJson["type"]!!.jsonPrimitive.content)

        // KOOK CardMessage type=10 with action-group buttons
        val (kookType, kookContent) = KookCommandListener.buildCardMessagePayload(menuReply)
        assertEquals(10, kookType)
        val cards = json.parseToJsonElement(kookContent).jsonArray
        val modules = cards[0].jsonObject["modules"]!!.jsonArray
        assertTrue(modules.any { it.jsonObject["type"]?.jsonPrimitive?.content == "action-group" })
    }

    @Test
    fun `upgraded outbound formatters emit gfm tables expandable logs and progress bars`() {
        val report = NotificationReport(
            status = NotificationReportStatus.SUCCESS,
            title = "Coastal Patrol Completed",
            summary = "All tasks succeeded.",
            tasks = NotificationReport.TaskSummary(
                total = 4,
                succeeded = 4,
                failed = 0,
                cancelled = 0,
                items = listOf(
                    NotificationReport.TaskItem("Coastal Fishing", true),
                    NotificationReport.TaskItem("Auto Cook", true),
                ),
            ),
            fishingSummary = NotificationReport.FishingSummary(
                sessions = 2,
                durationSecs = 1800,
                casts = 80,
                catches = 64,
                goldCount = 5,
                purpleCount = 12,
                normalCount = 47,
                radiantCount = 1,
                rareSpecies = listOf(
                    NotificationReport.RareCatchItem("Blue Tang", "purple", 4),
                ),
            ),
            logTail = listOf("[INFO] Step 1 done", "[INFO] Step 2 done"),
        )

        val sc = NotificationChannelFormatters.formatServerChan(report, ZoneOffset.UTC)
        assertTrue(sc.desp.contains("| :--- | :--- |"))
        assertFalse(sc.desp.contains("<div"))
        assertFalse(sc.desp.contains("<table"))

        val gotify = NotificationChannelFormatters.formatGotify(report, ZoneOffset.UTC)
        assertTrue(gotify.message.contains("| :--- | :--- |"))

        val tg = NotificationChannelFormatters.formatTelegramHtml(report, ZoneOffset.UTC)
        assertTrue(tg.text.contains("<blockquote expandable><pre>"))
        assertTrue(tg.text.contains("</pre></blockquote>"))

        val discord = NotificationChannelFormatters.formatDiscordEmbedJson(report, zoneId = ZoneOffset.UTC)
        assertTrue(discord.contains("4/4"))

        val kook = NotificationChannelFormatters.formatKook(report, ZoneOffset.UTC)
        assertEquals(10, kook.type)
        assertTrue(kook.content.contains("(4/4)"))

        val smtp = NotificationEmailFormatter.format(report, hasInlineImage = false, zoneId = ZoneOffset.UTC)
        assertTrue(smtp.htmlBody.contains("width:100%"))
    }
}
