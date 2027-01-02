package com.aliothmoon.maafw.notification.provider

import com.aliothmoon.maafw.notification.NotificationReport
import com.aliothmoon.maafw.notification.NotificationReportSeverity
import com.aliothmoon.maafw.notification.NotificationReportStatus
import com.aliothmoon.maafw.notification.NotificationTextSanitizer
import com.aliothmoon.maafw.notification.ReportLabels
import java.time.ZoneId
import kotlinx.serialization.json.Json
import kotlinx.serialization.json.int
import kotlinx.serialization.json.jsonArray
import kotlinx.serialization.json.jsonObject
import kotlinx.serialization.json.jsonPrimitive
import org.junit.Assert.assertEquals
import org.junit.Assert.assertFalse
import org.junit.Assert.assertNotNull
import org.junit.Assert.assertNull
import org.junit.Assert.assertTrue
import org.junit.Test

/**
 * 覆盖全部 12 个渠道的格式化规范、特殊字符转义、凭据脱敏与超长裁剪结构完整性。
 */
class NotificationChannelFormattersTest {

    private val zone: ZoneId = ZoneId.of("Asia/Shanghai")

    private fun zhLabels(): ReportLabels = ReportLabels(
        sectionOverview = "执行概览",
        sectionTasks = "任务明细",
        sectionFishing = "钓鱼小结",
        sectionProfit = "收益估算",
        sectionNotice = "提示说明",
        sectionLogs = "最近日志",
        fieldStatus = "状态",
        fieldProfile = "配置",
        fieldTime = "时间",
        fieldDuration = "耗时",
        fieldTasksProgress = "任务结果",
        fieldCurrentTask = "当前任务",
        fieldFishingDuration = "钓鱼用时",
        fieldFishingCatches = "钓获效率",
        fieldFishingEfficiency = "效率",
        fieldFishingEvents = "过程事件",
        fieldFishingRarity = "品质分布",
        fieldFishingSpecial = "特殊收获",
        fieldFishingRareList = "稀有鱼种",
        fieldFishingReason = "停机原因",
        fieldProfitDirect = "直卖",
        fieldProfitSoup = "时鱼汤",
        fieldProfitNote = "说明",
        unitHour = "小时",
        unitMinute = "分",
        unitSecond = "秒",
        unitSessions = "场",
        unitCasts = "抛竿",
        unitCatches = "上鱼",
        unitPerHour = "条/时",
        unitPots = "锅",
        unitCoins = "碎钱",
        labelSucceeded = "成功",
        labelFailed = "失败",
        labelCancelled = "取消",
        labelGold = "金",
        labelPurple = "紫",
        labelNormal = "普",
        labelUnknown = "未知",
        labelGoldShadow = "金影",
        labelRadiant = "焕彩",
        labelNewSpecies = "新图鉴",
        labelEscaped = "脱钩",
        labelBiteTimeouts = "等咬超时",
        labelReelTimeouts = "收线超时",
        labelTimeouts = "超时",
        labelEats = "补食",
        labelCatchRate = "收竿率",
        labelMoreFormat = "等共 +%1\$d 项",
        labelUnpricedFormat = "未含 %1\$d 条无价/未识别鱼获",
        labelRadiantKeptFormat = "已保留 %1\$d 条焕彩",
        defaultProfitDisclaimer = "估算仅供参考（按 1/2/3 星权重加权，非游戏实际结算）",
        qmsgHeaderFormat = "【%1\$s】",
        listSeparator = "、",
        colonSeparator = "：",
        footerBrand = "PetitMeow",
        attachmentHint = "下方附带本次任务完成截图",
    )

    private fun sampleReport(
        status: NotificationReportStatus = NotificationReportStatus.SUCCESS,
        compact: Boolean = false,
        logs: List<String> = listOf(
            "[14:01:02] 启动巡海钓鱼",
            "[14:30:15] 钓获 黄金突额隆头鱼 (金/焕彩)",
            "[15:23:40] 全部任务执行完毕",
        ),
        title: String = "任务已全部完成",
        summary: String = "共 3 个任务全部完成",
        alertDetail: String? = null,
    ): NotificationReport = NotificationReport(
        status = status,
        datePrefix = "12-15",
        title = title,
        summary = summary,
        statusLabel = when (status) {
            NotificationReportStatus.SUCCESS -> "全部完成"
            NotificationReportStatus.PARTIAL -> "部分失败"
            NotificationReportStatus.ERROR -> "执行失败"
            NotificationReportStatus.SERVICE_DIED -> "服务中断"
            NotificationReportStatus.MANUAL_STOP -> "手动停止"
            NotificationReportStatus.PROGRESS -> "运行中"
            else -> status.defaultLabel
        },
        profileName = "日常挂机",
        timing = NotificationReport.Timing(
            startedAtMs = 1_765_778_400_000L, // 2025-12-15 14:00:00 +08:00
            endedAtMs = 1_765_783_420_000L,   // 2025-12-15 15:23:40 +08:00
            durationSecs = 5020L,
        ),
        tasks = NotificationReport.TaskSummary(
            total = 3,
            succeeded = if (status == NotificationReportStatus.SUCCESS) 3 else 2,
            failed = if (status == NotificationReportStatus.SUCCESS) 0 else 1,
            items = listOf(
                NotificationReport.TaskItem("启动游戏", success = true),
                NotificationReport.TaskItem("巡海钓鱼", success = true),
                NotificationReport.TaskItem(
                    "杂货店补货",
                    success = status == NotificationReportStatus.SUCCESS,
                    detail = if (status == NotificationReportStatus.SUCCESS) null else "网络波动重试超时",
                ),
            ),
        ),
        fishingSummary = NotificationReport.FishingSummary(
            durationSecs = 4500L,
            sessions = 2,
            casts = 92,
            catches = 86,
            escaped = 3,
            timeouts = 2,
            eats = 1,
            catchesPerHour = 68.8,
            catchRatePct = 93.5,
            goldCount = 6,
            purpleCount = 22,
            normalCount = 58,
            goldShadowCount = 4,
            radiantCount = 2,
            newCount = 1,
            rareSpecies = listOf(
                NotificationReport.RareCatchItem("黄金突额隆头鱼", "gold", count = 2, radiantCount = 1),
                NotificationReport.RareCatchItem("蓝鳍金枪鱼", "purple", count = 4),
            ),
            profitEstimate = NotificationReport.ProfitEstimate(
                directWeightedCoins = 4280L,
                soupStrategyWeightedCoins = 5120L,
                soupPotCount = 29,
                unpricedCount = 2,
                excludedRadiantCount = 2,
            ),
            stopOrInterruptReason = if (status == NotificationReportStatus.ERROR) "无鱼获超时" else null,
        ),
        alertDetail = alertDetail,
        logTail = logs,
        compact = compact,
        timestampMs = 1_765_783_420_000L,
        labels = zhLabels(),
    )

    private fun adversarialReport(longLogCount: Int = 250): NotificationReport {
        val nasty = """<script>alert("xss")</script> & *bold* _italic_ [link](x) `code` ```fence``` \path\t\r\n{time}{status}@everyone @here"""
        val hugeLogs = (1..longLogCount).map { idx ->
            "[15:00:%02d] line=$idx <tag>&\"quote\"\\slash ```end``` {time} Bearer superSecretToken12345678".format(idx % 60)
        }
        return sampleReport(
            status = NotificationReportStatus.ERROR,
            title = "失败\r\nBcc: evil@x.com $nasty",
            summary = "异常详情: $nasty",
            alertDetail = "提示\n$nasty",
            logs = hugeLogs,
        )
    }

    @Test
    fun sanitizerRedactsSecretsAndProtectsSurrogates() {
        val raw = "auth=Bearer eyJhbGciOiJIUzI1NiJ9.abcdef token=abcd123456 https://alice:s3cret@example.com/a bot1234567:ABCDEFGHIJKLMNOPQRSTUVWX"
        val cleaned = NotificationTextSanitizer.sanitizeInline(raw, maxChars = 300)
        assertFalse(cleaned.contains("eyJhbGciOiJIUzI1NiJ9"))
        assertFalse(cleaned.contains("abcd123456"))
        assertFalse(cleaned.contains("s3cret"))
        assertFalse(cleaned.contains("ABCDEFGHIJKLMNOPQRSTUVWX"))
        assertTrue(cleaned.contains("[REDACTED]"))

        val emojis = "\uD83D\uDE00".repeat(30)
        val cutChars = NotificationTextSanitizer.safeTruncateChars(emojis, 15)
        assertTrue(cutChars.length <= 15)
        assertNoLoneHighSurrogate(cutChars)

        val cutBytes = NotificationTextSanitizer.safeTruncateUtf8(emojis, 25)
        assertTrue(cutBytes.encodeToByteArray().size <= 25)
        assertNoLoneHighSurrogate(cutBytes)
    }

    @Test
    fun serverChanEnforcesTitleLimitMarkdownEscapingAnd24KbCeiling() {
        val payload = NotificationChannelFormatters.formatServerChan(adversarialReport(longLogCount = 400), zone)

        assertTrue("title length=${payload.title.length}", payload.title.length <= 32)
        assertFalse('\n' in payload.title)
        assertFalse('\r' in payload.title)
        assertTrue("desp bytes=${payload.desp.encodeToByteArray().size}", payload.desp.encodeToByteArray().size <= 24_000)
        assertTrue(payload.desp.contains("### "))
        assertTrue(payload.desp.contains("钓鱼小结"))
        assertTrue(payload.desp.contains("收益估算"))
        assertTrue("newest log line should survive", payload.desp.contains("line=400"))
        assertFalse("secret should be redacted", payload.desp.contains("superSecretToken12345678"))
        // 确认代码块围栏成对闭合，日志里的 ``` 已被替换为 '''
        assertEquals(0, countOccurrences(payload.desp, "```") % 2)
    }

    @Test
    fun telegramHtmlEscapesEntitiesAndBalancesTagsUnder3900Chars() {
        val payload = NotificationChannelFormatters.formatTelegramHtml(adversarialReport(longLogCount = 300), zone)

        assertEquals("HTML", payload.parseMode)
        assertTrue("telegram len=${payload.text.length}", payload.text.length <= 3_900)
        assertFalse("raw <script> must be escaped", payload.text.contains("<script>"))
        assertTrue(payload.text.contains("&lt;script&gt;"))
        assertTrue(payload.text.contains("&amp;"))
        assertEquals(countOccurrences(payload.text, "<b>"), countOccurrences(payload.text, "</b>"))
        assertEquals(countOccurrences(payload.text, "<i>"), countOccurrences(payload.text, "</i>"))
        assertEquals(countOccurrences(payload.text, "<code>"), countOccurrences(payload.text, "</code>"))
        assertEquals(countOccurrences(payload.text, "<pre>"), countOccurrences(payload.text, "</pre>"))
        assertTrue(payload.text.contains("line=300"))
    }

    @Test
    fun discordEmbedMeetsAllLimitsSemanticColorAllowedMentionsAndAttachment() {
        val rawJson = NotificationChannelFormatters.formatDiscordEmbedJson(
            report = adversarialReport(longLogCount = 200),
            attachmentFileName = "screenshot.jpg",
            zoneId = zone,
        )
        val root = Json.parseToJsonElement(rawJson).jsonObject
        assertEquals(0, root["allowed_mentions"]!!.jsonObject["parse"]!!.jsonArray.size)

        val embed = root["embeds"]!!.jsonArray.single().jsonObject
        val title = embed["title"]!!.jsonPrimitive.content
        val desc = embed["description"]!!.jsonPrimitive.content
        val color = embed["color"]!!.jsonPrimitive.int
        val footer = embed["footer"]!!.jsonObject["text"]!!.jsonPrimitive.content
        val fields = embed["fields"]!!.jsonArray

        assertEquals(0xEF4444, color)
        assertTrue(title.length <= 256)
        assertTrue(desc.length <= 4096)
        assertTrue(footer.length <= 2048)
        assertTrue(fields.size <= 25)
        assertFalse(desc.contains("@everyone"))
        assertEquals("attachment://screenshot.jpg", embed["image"]!!.jsonObject["url"]!!.jsonPrimitive.content)

        var totalChars = title.length + desc.length + footer.length
        for (el in fields) {
            val f = el.jsonObject
            val name = f["name"]!!.jsonPrimitive.content
            val value = f["value"]!!.jsonPrimitive.content
            assertTrue(name.length <= 256)
            assertTrue(value.length <= 1024)
            totalChars += name.length + value.length
        }
        assertTrue("discord embed total=$totalChars", totalChars <= 6_000)

        // 成功状态为绿色且无图时不包含 image 字段
        val okEmbed = Json.parseToJsonElement(
            NotificationChannelFormatters.formatDiscordEmbedJson(sampleReport(NotificationReportStatus.SUCCESS), null, zone),
        ).jsonObject["embeds"]!!.jsonArray.single().jsonObject
        assertEquals(0x22C55E, okEmbed["color"]!!.jsonPrimitive.int)
        assertNull(okEmbed["image"])
    }

    @Test
    fun dingTalkUsesDoubleSpaceLineBreaksPreservesKeywordAndFits15Kb() {
        val payload = NotificationChannelFormatters.formatDingTalkMarkdown(adversarialReport(longLogCount = 350), zone)

        assertTrue(payload.title.startsWith("[PetitMeow]"))
        assertTrue(payload.title.length <= 64)
        assertFalse('\n' in payload.title)
        assertTrue(payload.markdownText.contains("[PetitMeow]"))
        assertTrue("DingTalk single line breaks must use two trailing spaces", payload.markdownText.contains("  \n"))
        assertTrue(
            "dingtalk bytes=${payload.markdownText.encodeToByteArray().size}",
            payload.markdownText.encodeToByteArray().size <= 15_000,
        )
        assertEquals(0, countOccurrences(payload.markdownText, "```") % 2)
    }

    @Test
    fun kookProducesValidCardMessageWithThemeAndModulesLimitAndKMarkdownFallback() {
        val cardPayload = NotificationChannelFormatters.formatKook(sampleReport(NotificationReportStatus.PARTIAL), zone)
        assertEquals(10, cardPayload.type)
        assertTrue(cardPayload.content.length <= 7_500)

        val arr = Json.parseToJsonElement(cardPayload.content).jsonArray
        val card = arr.single().jsonObject
        assertEquals("card", card["type"]!!.jsonPrimitive.content)
        assertEquals("warning", card["theme"]!!.jsonPrimitive.content)
        val modules = card["modules"]!!.jsonArray
        assertTrue(modules.size in 3..50)
        assertEquals("header", modules.first().jsonObject["type"]!!.jsonPrimitive.content)
        assertEquals("context", modules.last().jsonObject["type"]!!.jsonPrimitive.content)

        val kmd = NotificationChannelFormatters.formatKookKMarkdown(adversarialReport(longLogCount = 300), zone)
        assertTrue(kmd.length <= 8_000)
        assertEquals(0, countOccurrences(kmd, "```") % 2)
    }

    @Test
    fun smtpStripsHeaderInjectionEscapesHtmlAndEmbedsInlineCidWhenRequested() {
        val payload = NotificationEmailFormatter.format(adversarialReport(longLogCount = 150), hasInlineImage = true, zoneId = zone)

        assertFalse("subject must not contain CR", '\r' in payload.subject)
        assertFalse("subject must not contain LF", '\n' in payload.subject)
        assertTrue(payload.plainText.contains("钓鱼小结"))
        assertFalse("raw script tag must be escaped", payload.htmlBody.contains("<script>"))
        assertTrue(payload.htmlBody.contains("&lt;script&gt;"))
        assertTrue(payload.htmlBody.contains("&quot;xss&quot;"))
        assertTrue(payload.htmlBody.contains("cid:${NotificationEmailFormatter.INLINE_IMAGE_CID}"))
        assertTrue(payload.htmlBody.contains("估算仅供参考"))
        assertTrue(payload.htmlBody.contains("<pre"))

        val noImage = NotificationEmailFormatter.format(sampleReport(), hasInlineImage = false, zoneId = zone)
        assertFalse(noImage.htmlBody.contains("cid:${NotificationEmailFormatter.INLINE_IMAGE_CID}"))
    }

    @Test
    fun barkRespectsLevelSubtitleAndHard4096ByteApnsLimit() {
        val errPayload = NotificationChannelFormatters.formatBark(
            report = adversarialReport(longLogCount = 200),
            deviceKey = "k".repeat(400),
            zoneId = zone,
        )
        assertEquals("PetitMeow", errPayload.group)
        assertEquals("timeSensitive", errPayload.level)
        assertEquals(1, errPayload.isArchive)
        assertTrue("bark body bytes=${errPayload.body.encodeToByteArray().size}", errPayload.body.encodeToByteArray().size <= 2_400)
        assertTrue(
            "bark full APNs json bytes=${errPayload.requestJson.encodeToByteArray().size}",
            errPayload.requestJson.encodeToByteArray().size <= 4_096,
        )
        val parsed = Json.parseToJsonElement(errPayload.requestJson).jsonObject
        assertEquals("timeSensitive", parsed["level"]!!.jsonPrimitive.content)
        assertNotNull(parsed["title"])

        val okPayload = NotificationChannelFormatters.formatBark(sampleReport(NotificationReportStatus.SUCCESS), "dev-key", zone)
        assertEquals("active", okPayload.level)
        assertTrue(okPayload.subtitle.contains("86"))
    }

    @Test
    fun qmsgPlainCardHasZeroRawMarkdownSyntaxAndFits1800Chars() {
        val cleanCard = NotificationChannelFormatters.formatQmsgPlainCard(sampleReport(), zone)
        assertTrue(cleanCard.length <= QMSG_MAX_MSG_LENGTH)
        assertTrue(cleanCard.startsWith("【PetitMeow"))
        assertFalse("Qmsg should not emit Markdown headings", cleanCard.contains("### "))
        assertFalse("Qmsg should not emit Markdown bold markers", cleanCard.contains("**"))
        assertFalse("Qmsg should not emit Markdown code fences", cleanCard.contains("```"))
        assertTrue(cleanCard.contains("钓鱼小结"))
        assertTrue(cleanCard.contains("估算仅供参考"))

        val hugeCard = NotificationChannelFormatters.formatQmsgPlainCard(adversarialReport(longLogCount = 300), zone)
        assertTrue("qmsg len=${hugeCard.length}", hugeCard.length <= QMSG_MAX_MSG_LENGTH)
        assertTrue(hugeCard.contains("line=300"))
    }

    @Test
    fun gotifySetsMarkdownContentTypeAndSeverityPriorityWithin16kChars() {
        val ok = NotificationChannelFormatters.formatGotify(sampleReport(NotificationReportStatus.SUCCESS), zone)
        val warn = NotificationChannelFormatters.formatGotify(sampleReport(NotificationReportStatus.PARTIAL), zone)
        val err = NotificationChannelFormatters.formatGotify(adversarialReport(longLogCount = 400), zone)

        assertEquals("text/markdown", ok.contentType)
        assertEquals(5, ok.priority)
        assertEquals(7, warn.priority)
        assertEquals(8, err.priority)
        assertTrue(err.message.length <= 16_000)
        assertEquals(0, countOccurrences(err.message, "```") % 2)
    }

    @Test
    fun customWebhookEscapesJsonSafelyPreventsDoubleExpansionAndSupportsStructuredPlaceholders() {
        val template = """{"title":"{title}","content":"{content}","time":"{time}","status":"{status}","severity":"{severity}","event":"{event_type}","summary":{summary_json},"report":{report_json}}"""
        val report = adversarialReport(longLogCount = 20)

        val rendered = NotificationChannelFormatters.renderCustomWebhookBody(template, report, zone)
        val parsed = Json.parseToJsonElement(rendered).jsonObject

        assertEquals("error", parsed["status"]!!.jsonPrimitive.content)
        assertEquals("error", parsed["severity"]!!.jsonPrimitive.content)
        assertEquals("error", parsed["event"]!!.jsonPrimitive.content)

        // 单次扫描防二次展开：正文里的字面量 `{time}` `{status}` 必须原样保留而不是被替换成时间戳！
        val contentText = parsed["content"]!!.jsonPrimitive.content
        assertTrue("literal {time} must survive single-pass scan", contentText.contains("{time}"))
        assertTrue("literal {status} must survive single-pass scan", contentText.contains("{status}"))
        assertTrue("quotes and backslash must survive valid JSON parse", contentText.contains("\"xss\""))

        val summaryObj = parsed["summary"]!!.jsonObject
        assertEquals("error", summaryObj["status"]!!.jsonPrimitive.content)
        assertEquals(86, summaryObj["fishing"]!!.jsonObject["catches"]!!.jsonPrimitive.int)

        val reportObj = parsed["report"]!!.jsonObject
        assertEquals(3, reportObj["tasks"]!!.jsonObject["total"]!!.jsonPrimitive.int)
        assertEquals(
            4280L,
            reportObj["fishing"]!!.jsonObject["profit_estimate"]!!.jsonObject["direct_weighted_coins"]!!.jsonPrimitive.content.toLong(),
        )

        // 旧版模板同样修复引号/反斜杠/制表符 JSON 注入
        val legacyJson = NotificationChannelFormatters.renderLegacyWebhookBody(
            template = """{"t":"{title}","c":"{content}","ts":"{time}"}""",
            title = "标题 \"quoted\" \\path\nnext",
            content = "内容\t\"abc\"\\def\n{time}",
            timestampMs = 1_765_783_420_000L,
            zoneId = zone,
        )
        val legacyParsed = Json.parseToJsonElement(legacyJson).jsonObject
        assertTrue(legacyParsed["c"]!!.jsonPrimitive.content.contains("{time}"))
        assertTrue(legacyParsed["c"]!!.jsonPrimitive.content.contains("\"abc\"\\def"))
    }

    @Test
    fun compactReportOmitsDetailedTaskListAndLogsAcrossChannels() {
        val compact = sampleReport(compact = true)
        val tg = NotificationChannelFormatters.formatTelegramHtml(compact, zone)
        val qmsg = NotificationChannelFormatters.formatQmsgPlainCard(compact, zone)
        val smtp = NotificationEmailFormatter.format(compact, hasInlineImage = false, zoneId = zone)

        assertFalse(tg.text.contains("<pre>"))
        assertFalse(tg.text.contains("杂货店补货"))
        assertFalse(qmsg.contains("最近日志"))
        assertFalse(smtp.htmlBody.contains("<pre"))
        assertTrue(tg.text.contains("86"))
        assertTrue(qmsg.contains("86"))
    }

    @Test
    fun fishingReportSplitsBiteAndReelTimeoutsInTextAndWebhookJson() {
        val base = sampleReport()
        val baseSummary = requireNotNull(base.fishingSummary)
        val splitSummary = baseSummary.copy(
            escaped = 3,
            biteTimeouts = 2,
            reelTimeouts = 1,
            timeouts = 3,
        )
        val splitReport = base.copy(fishingSummary = splitSummary)

        val (_, plainBody) = splitReport.toPlainText(zone)
        assertTrue(plainBody.contains("脱钩 3"))
        assertTrue(plainBody.contains("等咬超时 2"))
        assertTrue(plainBody.contains("收线超时 1"))
        assertFalse(plainBody.contains("· 超时 "))

        val webhookJson = NotificationChannelFormatters.renderCustomWebhookBody(
            template = """{"report":{report_json}}""",
            report = splitReport,
            zoneId = zone,
        )
        val fishingObj = Json.parseToJsonElement(webhookJson).jsonObject["report"]!!
            .jsonObject["fishing"]!!.jsonObject
        assertEquals(3, fishingObj["escaped"]!!.jsonPrimitive.int)
        assertEquals(2, fishingObj["bite_timeouts"]!!.jsonPrimitive.int)
        assertEquals(1, fishingObj["reel_timeouts"]!!.jsonPrimitive.int)
        assertEquals(3, fishingObj["timeouts"]!!.jsonPrimitive.int)

        // 历史仅含聚合 timeouts 时优雅回退显示「超时 N」
        val legacyReport = base.copy(
            fishingSummary = baseSummary.copy(
                escaped = 1,
                biteTimeouts = 0,
                reelTimeouts = 0,
                timeouts = 4,
            ),
        )
        val (_, legacyBody) = legacyReport.toPlainText(zone)
        assertTrue(legacyBody.contains("超时 4"))
        assertFalse(legacyBody.contains("等咬超时"))
        assertFalse(legacyBody.contains("收线超时"))
    }

    @Test
    fun unifiedEnterpriseLayoutAcrossChannelsIncludesProgressBarRareBadgesAndConditionalUnidentifiedNotice() {
        val withUnidentified = NotificationReport(
            status = NotificationReportStatus.SUCCESS,
            title = "Fishing Complete",
            summary = "Coastal run finished",
            profileName = "Coastal",
            tasks = NotificationReport.TaskSummary(total = 10, succeeded = 7, failed = 0),
            fishingSummary = NotificationReport.FishingSummary(
                durationSecs = 900L,
                sessions = 1,
                casts = 40,
                catches = 30,
                catchesPerHour = 120.0,
                catchRatePct = 75.0,
                goldCount = 2,
                purpleCount = 4,
                normalCount = 21,
                unknownCount = 3,
                unidentifiedCount = 3,
                rareSpecies = listOf(
                    NotificationReport.RareCatchItem("Golden Koi", "gold", 2, 1),
                    NotificationReport.RareCatchItem("Blue Tang", "purple", 4, 0),
                ),
                stopOrInterruptReason = null,
            ),
        )

        val sc = NotificationChannelFormatters.formatServerChan(withUnidentified, zone)
        assertTrue(sc.desp.contains("[███████░░░] 70%"))
        assertTrue(sc.desp.contains("\uD83D\uDFE8Golden Koix2"))
        assertTrue(sc.desp.contains("\uD83D\uDFEABlue Tangx4"))
        assertTrue(sc.desp.contains("Not recorded"))
        assertTrue(sc.desp.contains("3 unidentified"))

        val tg = NotificationChannelFormatters.formatTelegramHtml(withUnidentified, zone)
        assertTrue(tg.text.contains("[███████░░░] 70%"))
        assertTrue(tg.text.contains("\uD83D\uDFE8Golden Koix2"))
        assertTrue(tg.text.contains("3 unidentified"))

        val dt = NotificationChannelFormatters.formatDingTalkMarkdown(withUnidentified, zone)
        assertTrue(dt.markdownText.contains("[███████░░░] 70%"))
        assertTrue(dt.markdownText.contains("\uD83D\uDFE8Golden Koix2"))

        val qmsg = NotificationChannelFormatters.formatQmsgPlainCard(withUnidentified, zone)
        assertFalse("Qmsg must not contain raw Markdown bold", qmsg.contains("**"))
        assertFalse("Qmsg must not contain raw Markdown heading", qmsg.contains("### "))
        assertTrue(qmsg.contains("3 unidentified"))

        // 当 unidentifiedCount == 0 且 unknownCount == 0 时绝不输出未识别提示
        val cleanFish = withUnidentified.copy(
            fishingSummary = withUnidentified.fishingSummary!!.copy(
                unknownCount = 0,
                unidentifiedCount = 0,
                stopOrInterruptReason = "Bag full",
            ),
        )
        val scClean = NotificationChannelFormatters.formatServerChan(cleanFish, zone)
        assertTrue(scClean.desp.contains("Bag full"))
        assertFalse(scClean.desp.contains("unidentified"))
    }

    @Test
    fun deviceBatteryRendersAcrossAllBotAndWebhookChannelsAndOmitsWhenNull() {
        val reportWithBattery = sampleReport().copy(
            deviceBattery = NotificationReport.DeviceBattery(percent = 76, charging = true),
        )
        val (_, plainBody) = reportWithBattery.toPlainText(zone)
        assertTrue(plainBody.contains("76%"))
        assertTrue(plainBody.contains("Charging"))

        val qqRendered = com.aliothmoon.maafw.notification.qqbot.QqBotMessageFormatter.formatReport(
            reportWithBattery,
            zoneId = zone,
        )
        assertTrue(qqRendered.markdown.contains("76% (Charging)"))
        assertTrue(qqRendered.plainText.contains("76% (Charging)"))

        val tg = NotificationChannelFormatters.formatTelegramHtml(reportWithBattery, zone)
        assertTrue(tg.text.contains("76% (Charging)"))

        val discordJson = NotificationChannelFormatters.formatDiscordEmbedJson(reportWithBattery, zoneId = zone)
        assertTrue(discordJson.contains("76% (Charging)"))

        val kook = NotificationChannelFormatters.formatKook(reportWithBattery, zone)
        assertTrue(kook.content.contains("76% (Charging)"))

        val sc = NotificationChannelFormatters.formatServerChan(reportWithBattery, zone)
        assertTrue(sc.desp.contains("76% (Charging)"))

        val dt = NotificationChannelFormatters.formatDingTalkMarkdown(reportWithBattery, zone)
        assertTrue(dt.markdownText.contains("76% (Charging)"))

        val bark = NotificationChannelFormatters.formatBark(reportWithBattery, deviceKey = "dev-key", zoneId = zone)
        assertTrue(bark.body.contains("76% (Charging)"))

        val qmsg = NotificationChannelFormatters.formatQmsgPlainCard(reportWithBattery, zone)
        assertTrue(qmsg.contains("76% (Charging)"))

        val smtp = NotificationEmailFormatter.format(reportWithBattery, zoneId = zone)
        assertTrue(smtp.htmlBody.contains("76% (Charging)"))

        val webhookJson = NotificationChannelFormatters.renderCustomWebhookBody(
            template = """{"battery":"{battery}","summary":{summary_json},"report":{report_json}}""",
            report = reportWithBattery,
            zoneId = zone,
        )
        val parsed = Json.parseToJsonElement(webhookJson).jsonObject
        assertEquals("76% (Charging)", parsed["battery"]!!.jsonPrimitive.content)
        assertEquals(76, parsed["summary"]!!.jsonObject["battery_pct"]!!.jsonPrimitive.int)
        assertEquals(76, parsed["report"]!!.jsonObject["device_battery"]!!.jsonObject["percent"]!!.jsonPrimitive.int)

        // 未采集到电量时严格省略，绝不伪造 0%
        val reportWithoutBattery = sampleReport().copy(deviceBattery = null)
        val (_, plainNoBat) = reportWithoutBattery.toPlainText(zone)
        assertFalse(plainNoBat.contains("Battery:"))
        val webhookNoBat = NotificationChannelFormatters.renderCustomWebhookBody(
            template = """{"summary":{summary_json},"report":{report_json}}""",
            report = reportWithoutBattery,
            zoneId = zone,
        )
        val parsedNoBat = Json.parseToJsonElement(webhookNoBat).jsonObject
        assertFalse(parsedNoBat["summary"]!!.jsonObject.containsKey("battery_pct"))
        assertFalse(parsedNoBat["report"]!!.jsonObject.containsKey("device_battery"))
    }

    private fun countOccurrences(haystack: String, needle: String): Int {
        var count = 0
        var idx = haystack.indexOf(needle)
        while (idx >= 0) {
            count++
            idx = haystack.indexOf(needle, idx + needle.length)
        }
        return count
    }

    private fun assertNoLoneHighSurrogate(text: String) {
        val loneHigh = text.indices.any { i ->
            text[i].isHighSurrogate() && text.getOrNull(i + 1)?.isLowSurrogate() != true
        }
        assertFalse("found lone high surrogate in: $text", loneHigh)
    }
}
