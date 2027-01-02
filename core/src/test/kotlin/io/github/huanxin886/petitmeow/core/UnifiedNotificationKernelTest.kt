package io.github.huanxin886.petitmeow.core

import io.github.huanxin886.petitmeow.core.notification.ChannelSubscription
import io.github.huanxin886.petitmeow.core.notification.DispatchDecision
import io.github.huanxin886.petitmeow.core.notification.DomainSection
import io.github.huanxin886.petitmeow.core.notification.EventQueueSummary
import io.github.huanxin886.petitmeow.core.notification.EventTiming
import io.github.huanxin886.petitmeow.core.notification.NotificationEventType
import io.github.huanxin886.petitmeow.core.notification.NotificationRateLimiter
import io.github.huanxin886.petitmeow.core.notification.NotificationSeverity
import io.github.huanxin886.petitmeow.core.notification.NotificationTemplateConfig
import io.github.huanxin886.petitmeow.core.notification.NotificationTemplatePreset
import io.github.huanxin886.petitmeow.core.notification.NotificationThrottleRule
import io.github.huanxin886.petitmeow.core.notification.QuietHoursPolicy
import io.github.huanxin886.petitmeow.core.notification.QuietPeriod
import io.github.huanxin886.petitmeow.core.notification.SuppressionReason
import io.github.huanxin886.petitmeow.core.notification.TaskDomainResolver
import io.github.huanxin886.petitmeow.core.notification.TaskDomains
import io.github.huanxin886.petitmeow.core.notification.TaskFilterMode
import io.github.huanxin886.petitmeow.core.notification.TaskFilterRule
import io.github.huanxin886.petitmeow.core.notification.TaskNotificationEvent
import io.github.huanxin886.petitmeow.core.notification.TaskNotificationTemplateEngine
import io.github.huanxin886.petitmeow.core.notification.TaskRef
import io.github.huanxin886.petitmeow.core.notification.TimingBottleneckItem
import io.github.huanxin886.petitmeow.core.notification.UnifiedNotificationPolicyConfig
import org.junit.Assert.assertEquals
import org.junit.Assert.assertFalse
import org.junit.Assert.assertNotNull
import org.junit.Assert.assertNull
import org.junit.Assert.assertTrue
import org.junit.Test
import java.time.ZoneId
import java.time.ZonedDateTime

class UnifiedNotificationKernelTest {

    private val shanghai: ZoneId = ZoneId.of("Asia/Shanghai")

    @Test
    fun `task domain resolver covers all 50 known tasks and resolves bazaar, woodcutting and ext daily cleanly`() {
        assertEquals(50, TaskDomainResolver.ALL_KNOWN_TASK_IDS.size)
        assertEquals(50, TaskDomainResolver.TASKS_BY_DOMAIN.values.sumOf { it.size })
        assertEquals(TaskDomains.ROUTINE, TaskDomainResolver.resolveDomain("PetitDailyFriendChat"))
        assertEquals(TaskDomains.ROUTINE, TaskDomainResolver.resolveDomain("PetitDailyNeighbor"))

        val woodRef = TaskDomainResolver.taskRefOf("PetitAutoWoodcutting", displayName = "Auto Woodcutting")
        val bazaarRef = TaskDomainResolver.taskRefOf("PetitBazaarBridgeFishing", displayName = "Bazaar Bridge")
        val flowerRef = TaskDomainResolver.taskRefOf("PetitAutoFlowerPicking", displayName = "Flower Picking")
        val cookRef = TaskDomainResolver.taskRefOf("PetitAutoCooking", displayName = "Cooking")

        assertEquals(TaskDomains.WOODCUTTING, woodRef.domain)
        assertEquals(TaskDomains.FISHING, bazaarRef.domain)
        assertEquals(TaskDomains.FLOWER, flowerRef.domain)
        assertEquals(TaskDomains.CRAFT_SHOP, cookRef.domain)
        assertTrue(TaskDomainResolver.isWoodcutting(woodRef))
        assertFalse(TaskDomainResolver.isWoodcutting(bazaarRef))
        assertTrue(TaskDomainResolver.isBazaarBridgeFishing(bazaarRef))
        assertFalse(TaskDomainResolver.isBazaarBridgeFishing(woodRef))

        val extDailyTasks = listOf(
            "PetitExtStarAnchor",
            "PetitExtYunguoCommission",
            "PetitExtCropMarket",
            "PetitExtPhoto78",
            "PetitExtRebelStone",
            "PetitExtNpcGift",
            "PetitExtLucaTree",
        )
        for (extTask in extDailyTasks) {
            assertEquals(TaskDomains.ROUTINE, TaskDomainResolver.resolveDomain(extTask))
        }
        // 兼容历史/遗留共享动作名 PetitExtendedDaily
        assertEquals(TaskDomains.ROUTINE, TaskDomainResolver.resolveDomain("PetitExtendedDaily"))
    }

    @Test
    fun `task filter supports ALL, INCLUDE_ONLY and EXCLUDE by taskId and domain with multi-task semantics`() {
        val fishTask = TaskDomainResolver.taskRefOf("PetitCoastalFishing")
        val woodTask = TaskDomainResolver.taskRefOf("PetitAutoWoodcutting")
        val startTask = TaskDomainResolver.taskRefOf("PetitStartApp")

        val fishEvent = TaskNotificationEvent(
            eventId = "e-fish",
            type = NotificationEventType.PROGRESS_TICK,
            taskRef = fishTask,
            timestampMs = 1_000L,
        )
        val woodEvent = TaskNotificationEvent(
            eventId = "e-wood",
            type = NotificationEventType.PROGRESS_TICK,
            taskRef = woodTask,
            timestampMs = 1_000L,
        )
        val multiRunEvent = TaskNotificationEvent(
            eventId = "e-run",
            type = NotificationEventType.RUN_COMPLETED,
            involvedTasks = listOf(startTask, fishTask),
            timestampMs = 1_000L,
        )
        val startOnlyEvent = TaskNotificationEvent(
            eventId = "e-start-only",
            type = NotificationEventType.RUN_COMPLETED,
            involvedTasks = listOf(startTask),
            timestampMs = 1_000L,
        )
        val testEvent = TaskNotificationEvent(
            eventId = "e-test",
            type = NotificationEventType.TEST,
            taskRef = woodTask,
            timestampMs = 1_000L,
        )

        // INCLUDE_ONLY by taskId + domain
        val includeRule = TaskFilterRule(
            mode = TaskFilterMode.INCLUDE_ONLY,
            taskIds = setOf("PetitCoastalFishing"),
            domains = setOf(TaskDomains.FLOWER),
        )
        assertTrue(includeRule.matchesEvent(fishEvent))
        assertFalse(includeRule.matchesEvent(woodEvent))
        assertTrue(includeRule.matchesEvent(multiRunEvent))
        assertFalse(includeRule.matchesEvent(startOnlyEvent))
        assertTrue("TEST always bypasses filter", includeRule.matchesEvent(testEvent))

        // EXCLUDE by taskId: excluding PetitStartApp must NOT suppress a run that also ran PetitCoastalFishing
        val excludeStart = TaskFilterRule(
            mode = TaskFilterMode.EXCLUDE,
            taskIds = setOf("PetitStartApp"),
        )
        assertTrue(excludeStart.matchesEvent(multiRunEvent))
        assertFalse(excludeStart.matchesEvent(startOnlyEvent))
        assertTrue(excludeStart.matchesEvent(fishEvent))

        // EXCLUDE by domain
        val excludeWoodDomain = TaskFilterRule(
            mode = TaskFilterMode.EXCLUDE,
            domains = setOf(TaskDomains.WOODCUTTING),
        )
        assertFalse(excludeWoodDomain.matchesEvent(woodEvent))
        assertTrue(excludeWoodDomain.matchesEvent(fishEvent))
    }

    @Test
    fun `quiet hours handles cross-midnight windows and ERROR severity bypass`() {
        var nowMs = ZonedDateTime.of(2026, 12, 22, 1, 30, 0, 0, shanghai).toInstant().toEpochMilli()
        val limiter = NotificationRateLimiter(clock = { nowMs }, zoneId = { shanghai })
        val policy = UnifiedNotificationPolicyConfig(
            quietHours = QuietHoursPolicy(
                enabled = true,
                periods = listOf(QuietPeriod(23, 8), QuietPeriod(12, 14)),
                bypassSeverities = setOf(NotificationSeverity.ERROR),
            ),
        )

        val infoEvent = TaskNotificationEvent(
            eventId = "e-info",
            type = NotificationEventType.PROGRESS_TICK,
            severity = NotificationSeverity.INFO,
            timestampMs = nowMs,
        )
        val errorEvent = TaskNotificationEvent(
            eventId = "e-err",
            type = NotificationEventType.RUN_FAILED,
            severity = NotificationSeverity.ERROR,
            timestampMs = nowMs,
        )

        // 01:30 inside 23-8 -> INFO suppressed, ERROR bypasses
        assertEquals(
            DispatchDecision.Suppressed(SuppressionReason.QUIET_HOURS),
            limiter.evaluateGlobal(infoEvent, policy, nowMs),
        )
        assertEquals(
            DispatchDecision.Allow(1),
            limiter.evaluateGlobal(errorEvent, policy, nowMs),
        )

        // 13:15 inside 12-14 -> INFO suppressed
        nowMs = ZonedDateTime.of(2026, 12, 22, 13, 15, 0, 0, shanghai).toInstant().toEpochMilli()
        assertEquals(
            DispatchDecision.Suppressed(SuppressionReason.QUIET_HOURS),
            limiter.evaluateGlobal(infoEvent, policy, nowMs),
        )

        // 08:00 right boundary (exclusive) -> INFO allowed
        nowMs = ZonedDateTime.of(2026, 12, 22, 8, 0, 0, 0, shanghai).toInstant().toEpochMilli()
        assertEquals(
            DispatchDecision.Allow(1),
            limiter.evaluateGlobal(infoEvent, policy, nowMs),
        )
    }

    @Test
    fun `rate limiter enforces per-event interval, bounded TTL dedup, per-channel overrides and coalescing`() {
        var nowMs = 100_000L
        val limiter = NotificationRateLimiter(clock = { nowMs }, zoneId = { shanghai })

        // 1. Bounded TTL dedup (capacity = 3, TTL = 10_000ms)
        val dedupPolicy = UnifiedNotificationPolicyConfig(
            throttle = NotificationThrottleRule(
                dedupTtlMs = 10_000L,
                maxDedupEntries = 3,
            ),
        )
        fun alert(key: String) = TaskNotificationEvent(
            eventId = "ev-$key",
            type = NotificationEventType.TASK_ALERT,
            taskRef = TaskDomainResolver.taskRefOf("PetitCoastalFishing"),
            dedupKey = key,
            timestampMs = nowMs,
        )

        assertEquals(DispatchDecision.Allow(1), limiter.evaluateGlobal(alert("k1"), dedupPolicy, nowMs))
        val dup = limiter.evaluateGlobal(alert("k1"), dedupPolicy, nowMs + 2_000L)
        assertTrue(dup is DispatchDecision.Suppressed && dup.reason == SuppressionReason.DUPLICATE_TTL)
        assertEquals(DispatchDecision.Allow(1), limiter.evaluateGlobal(alert("k2"), dedupPolicy, nowMs + 3_000L))
        assertEquals(DispatchDecision.Allow(1), limiter.evaluateGlobal(alert("k3"), dedupPolicy, nowMs + 4_000L))
        assertEquals(3, limiter.dedupEntryCount())
        // 4th distinct key evicts oldest ("k1"), keeping entry count strictly <= 3
        assertEquals(DispatchDecision.Allow(1), limiter.evaluateGlobal(alert("k4"), dedupPolicy, nowMs + 5_000L))
        assertEquals(3, limiter.dedupEntryCount())
        assertEquals(DispatchDecision.Allow(1), limiter.evaluateGlobal(alert("k1"), dedupPolicy, nowMs + 5_100L))
        // After TTL expires, "k4" is allowed again
        assertEquals(DispatchDecision.Allow(1), limiter.evaluateGlobal(alert("k4"), dedupPolicy, nowMs + 20_000L))

        // 2. Per-(eventType, taskId) min interval
        val intervalLimiter = NotificationRateLimiter(clock = { nowMs }, zoneId = { shanghai })
        val intervalPolicy = UnifiedNotificationPolicyConfig(
            throttle = NotificationThrottleRule(minIntervalMs = 30_000L, channelMinIntervalMs = 15_000L),
            channelSubscriptions = mapOf(
                "Telegram" to ChannelSubscription(
                    channelId = "Telegram",
                    autoPushEnabled = true,
                    subscribedEvents = setOf(NotificationEventType.RUN_COMPLETED, NotificationEventType.RARE_EVENT),
                    taskFilterOverride = TaskFilterRule(
                        mode = TaskFilterMode.INCLUDE_ONLY,
                        domains = setOf(TaskDomains.FISHING),
                    ),
                ),
                "Bark" to ChannelSubscription(
                    channelId = "Bark",
                    autoPushEnabled = false,
                ),
            ),
        )
        val fishAlert = TaskNotificationEvent(
            eventId = "a1",
            type = NotificationEventType.TASK_ALERT,
            taskRef = TaskDomainResolver.taskRefOf("PetitCoastalFishing"),
            timestampMs = nowMs,
        )
        val woodAlert = fishAlert.copy(
            eventId = "a2",
            taskRef = TaskDomainResolver.taskRefOf("PetitAutoWoodcutting"),
        )
        assertEquals(DispatchDecision.Allow(1), intervalLimiter.evaluateGlobal(fishAlert, intervalPolicy, nowMs))
        val throttled = intervalLimiter.evaluateGlobal(fishAlert, intervalPolicy, nowMs + 10_000L)
        assertTrue(throttled is DispatchDecision.Suppressed && throttled.reason == SuppressionReason.EVENT_THROTTLED)
        assertEquals(20_000L, (throttled as DispatchDecision.Suppressed).retryAfterMs)
        // Different task is NOT blocked by fishAlert's interval
        assertEquals(DispatchDecision.Allow(1), intervalLimiter.evaluateGlobal(woodAlert, intervalPolicy, nowMs + 10_000L))
        // After 30s fishAlert passes
        assertEquals(DispatchDecision.Allow(1), intervalLimiter.evaluateGlobal(fishAlert, intervalPolicy, nowMs + 30_000L))

        // 3. Per-channel override + channel interval
        val fishRare = TaskNotificationEvent(
            eventId = "r1",
            type = NotificationEventType.RARE_EVENT,
            taskRef = TaskDomainResolver.taskRefOf("PetitCoastalFishing"),
            timestampMs = nowMs,
        )
        val woodRare = fishRare.copy(eventId = "r2", taskRef = TaskDomainResolver.taskRefOf("PetitAutoWoodcutting"))
        assertEquals(
            DispatchDecision.Suppressed(SuppressionReason.CHANNEL_DISABLED),
            intervalLimiter.evaluateChannel("Bark", fishRare, intervalPolicy, nowMs),
        )
        assertEquals(
            DispatchDecision.Suppressed(SuppressionReason.CHANNEL_EVENT_UNSUBSCRIBED),
            intervalLimiter.evaluateChannel("Telegram", fishAlert, intervalPolicy, nowMs),
        )
        assertEquals(
            DispatchDecision.Suppressed(SuppressionReason.CHANNEL_TASK_FILTERED),
            intervalLimiter.evaluateChannel("Telegram", woodRare, intervalPolicy, nowMs),
        )
        assertEquals(
            DispatchDecision.Allow(1),
            intervalLimiter.evaluateChannel("Telegram", fishRare, intervalPolicy, nowMs),
        )
        val chanThrottled = intervalLimiter.evaluateChannel("Telegram", fishRare, intervalPolicy, nowMs + 5_000L)
        assertTrue(chanThrottled is DispatchDecision.Suppressed && chanThrottled.reason == SuppressionReason.CHANNEL_THROTTLED)
        assertEquals(
            DispatchDecision.Allow(1),
            intervalLimiter.evaluateChannel("Telegram", fishRare, intervalPolicy, nowMs + 15_000L),
        )

        // 4. Coalescing high-frequency events (e.g. burst of Radiant catches)
        val coalescePolicy = UnifiedNotificationPolicyConfig(
            throttle = NotificationThrottleRule(coalesceWindowMs = 15_000L),
        )
        val c1 = fishRare.copy(eventId = "c1", title = "Radiant Catch", summary = "Golden Koi #1", coalesceGroupKey = "radiant:run1")
        val c2 = fishRare.copy(eventId = "c2", title = "Radiant Catch", summary = "Silver Carp #2", coalesceGroupKey = "radiant:run1")
        val d1 = intervalLimiter.evaluateGlobal(c1, coalescePolicy, 500_000L)
        val d2 = intervalLimiter.evaluateGlobal(c2, coalescePolicy, 505_000L)
        assertTrue(d1 is DispatchDecision.Coalesced && d1.pendingCount == 1 && d1.flushAtMs == 515_000L)
        assertTrue(d2 is DispatchDecision.Coalesced && d2.pendingCount == 2 && d2.flushAtMs == 515_000L)
        assertEquals(515_000L, intervalLimiter.nextCoalesceFlushAtMs())
        assertTrue(intervalLimiter.drainReadyCoalesced(514_999L).isEmpty())

        val drained = intervalLimiter.drainReadyCoalesced(515_000L)
        assertEquals(1, drained.size)
        assertEquals(2, drained.single().events.size)
        assertTrue(drained.single().mergedEvent.summary.contains("Golden Koi #1"))
        assertTrue(drained.single().mergedEvent.summary.contains("Silver Carp #2"))
        assertNull(intervalLimiter.nextCoalesceFlushAtMs())
    }

    @Test
    fun `template engine renders all placeholders safely in single pass and prevents double expansion`() {
        val ts = ZonedDateTime.of(2026, 12, 22, 14, 30, 5, 0, shanghai).toInstant().toEpochMilli()
        val event = TaskNotificationEvent(
            eventId = "ev-tpl",
            executionId = "exec-1",
            type = NotificationEventType.RUN_COMPLETED,
            severity = NotificationSeverity.SUCCESS,
            taskRef = TaskRef("PetitCoastalFishing", "inst-1", "Coastal Fishing", TaskDomains.FISHING),
            profileName = "Daily {logs}",
            title = "All Done {summary} {brand}",
            summary = "Injected literal {title} and {error_code}",
            statusLabel = "Completed",
            timing = EventTiming(startedAtMs = ts - 3_660_000L, endedAtMs = ts, durationSecs = 3_660L),
            queue = EventQueueSummary(total = 4, succeeded = 3, failed = 1, currentTaskName = "Coastal Fishing"),
            errorCode = "ERR_NONE",
            stopReason = "Target reached",
            timingBottlenecks = listOf(
                TimingBottleneckItem("capture", "frame_grab", count = 200, exclMs = 380.0, avgMs = 1.9, p95Ms = 4.2),
                TimingBottleneckItem("ocr", "fish_name", count = 40, exclMs = 210.0, avgMs = 5.2, p95Ms = 12.0),
                TimingBottleneckItem("touch", "tap", count = 50, exclMs = 15.0, avgMs = 0.3, p95Ms = 1.0),
            ),
            sections = listOf(
                DomainSection.KeyValues(
                    id = "fishing",
                    title = "Fishing Summary",
                    icon = "\uD83C\uDFA3",
                    entries = listOf(
                        DomainSection.KeyValues.Entry("Catches", "42"),
                        DomainSection.KeyValues.Entry("Rate", "84.0/h"),
                    ),
                ),
            ),
            logTail = listOf("[14:30:01] Caught Golden Koi", "[14:30:05] Done"),
            timestampMs = ts,
        )

        // 1. Default template uses PetitMeow brand, top-2 timing bottlenecks, and prevents double expansion
        val defaultDoc = TaskNotificationTemplateEngine.render(
            event = event,
            config = NotificationTemplateConfig(preset = NotificationTemplatePreset.DEFAULT),
            zoneId = shanghai,
        )
        assertEquals("PetitMeow", defaultDoc.brand)
        assertTrue(defaultDoc.title.startsWith("[PetitMeow]"))
        assertTrue("literal {summary} inside title must not expand", defaultDoc.title.contains("{summary}"))
        assertTrue("literal {brand} inside title must not expand", defaultDoc.title.contains("{brand}"))
        assertTrue("literal {title} inside summary must not expand", defaultDoc.plainBody.contains("{title}"))
        assertTrue("literal {error_code} inside summary must not expand", defaultDoc.plainBody.contains("{error_code}"))
        assertTrue(defaultDoc.plainBody.contains("capture/frame_grab"))
        assertTrue(defaultDoc.plainBody.contains("ocr/fish_name"))
        assertFalse("Top-2 limit should omit 3rd bottleneck", defaultDoc.plainBody.contains("touch/tap"))
        assertTrue(defaultDoc.markdownBody.contains("#### \uD83C\uDFA3 Fishing Summary"))

        // 2. Custom template with custom brand and all 18 placeholders
        val customDoc = TaskNotificationTemplateEngine.render(
            event = event,
            config = NotificationTemplateConfig(
                preset = NotificationTemplatePreset.CUSTOM,
                brand = "MyCatBot",
                customTitleTemplate = "[{brand}] {badge} {date} {time} {title}",
                customBodyTemplate = "{profile}|{task_name}|{domain}|{status}|{severity}|{duration}|{queue}|{timing_summary}|{stop_reason}|{error_code}\n{sections}\n{logs}",
            ),
            zoneId = shanghai,
        )
        assertEquals("MyCatBot", customDoc.brand)
        assertTrue(customDoc.title.startsWith("[MyCatBot]"))
        assertTrue(customDoc.title.contains("12-22 14:30:05"))
        assertTrue(customDoc.plainBody.contains("Daily {logs}|Coastal Fishing|fishing|Completed|success|1h1m|"))
        assertTrue(customDoc.plainBody.contains("[██████████] 100%"))
        assertTrue(customDoc.plainBody.contains("Target reached|ERR_NONE"))
        assertTrue(customDoc.plainBody.contains("Caught Golden Koi"))
    }

    @Test
    fun `unified policy config round-trips cleanly via JSON and tolerates corrupt input`() {
        val original = UnifiedNotificationPolicyConfig(
            taskFilter = TaskFilterRule(
                mode = TaskFilterMode.INCLUDE_ONLY,
                taskIds = setOf("PetitCoastalFishing", "PetitAutoWoodcutting"),
                domains = setOf(TaskDomains.FLOWER),
            ),
            throttle = NotificationThrottleRule(
                minIntervalMs = 45_000L,
                channelMinIntervalMs = 10_000L,
                progressIntervalMin = 15,
                dedupTtlMs = 300_000L,
                maxDedupEntries = 256,
                coalesceWindowMs = 20_000L,
            ),
            quietHours = QuietHoursPolicy(
                enabled = true,
                periods = listOf(QuietPeriod(23, 7), QuietPeriod(12, 13)),
                bypassSeverities = setOf(NotificationSeverity.ERROR, NotificationSeverity.WARNING),
            ),
            channelSubscriptions = mapOf(
                "Telegram" to ChannelSubscription(
                    channelId = "Telegram",
                    autoPushEnabled = true,
                    subscribedEvents = setOf(NotificationEventType.RUN_FAILED),
                    templateId = "compact",
                ),
            ),
            template = NotificationTemplateConfig(
                preset = NotificationTemplatePreset.CUSTOM,
                brand = "PetitMeow",
                customTitleTemplate = "[{brand}] {title}",
                customBodyTemplate = "{summary}",
            ),
            sendOnStart = true,
            externalAlertPushEnabled = true,
            externalTimeLimitPushEnabled = true,
        )

        val encoded = original.toJson()
        val decoded = UnifiedNotificationPolicyConfig.fromJsonOrDefault(encoded)
        assertEquals(original, decoded)

        // Corrupt JSON falls back safely to defaults
        val fallback = UnifiedNotificationPolicyConfig.fromJsonOrDefault("{not-valid-json")
        assertEquals(UnifiedNotificationPolicyConfig(), fallback)
        assertEquals(TaskFilterMode.ALL, fallback.taskFilter.mode)
        assertFalse(fallback.sendOnStart)
        assertFalse(fallback.externalAlertPushEnabled)
        assertNotNull(TaskNotificationTemplateEngine.renderProgressBar(700))
        assertEquals("[███████░░░] 70%", TaskNotificationTemplateEngine.renderProgressBar(700))
    }

    private fun makeEvent(
        type: NotificationEventType,
        taskId: String,
        dedupKey: String? = null,
        title: String = "Title",
        summary: String = "Summary",
        timestampMs: Long = 1_000_000L,
    ): TaskNotificationEvent = TaskNotificationEvent(
        eventId = "ev-$timestampMs",
        type = type,
        taskRef = TaskDomainResolver.taskRefOf(taskId),
        title = title,
        summary = summary,
        timestampMs = timestampMs,
        dedupKey = dedupKey,
    )

    @Test
    fun rateLimiter_handlesClockRollbackDeferredDedupWriteChannelReadOnlyAndExecutionPartition() {
        var nowMs = 1_000_000L
        val overflows = mutableListOf<String>()
        val limiter = NotificationRateLimiter(
            clock = { nowMs },
            zoneId = { shanghai },
            onOverflow = { overflows += it },
        )
        val policy = UnifiedNotificationPolicyConfig(
            throttle = NotificationThrottleRule(
                minIntervalMs = 30_000L,
                channelMinIntervalMs = 60_000L,
                dedupTtlMs = 60_000L,
            ),
        )
        val base = makeEvent(
            type = NotificationEventType.TASK_ALERT,
            taskId = "PetitCoastalFishing",
            dedupKey = "alert-1",
            timestampMs = nowMs,
        )

        // 1. 首次放行，写入去重键与事件间隔
        assertEquals(DispatchDecision.Allow(1), limiter.evaluateGlobal(base, policy, nowMs))
        // 5s 后不同 dedupKey 但同 (type, taskId) 被 EVENT_THROTTLED 拦截 -> 不应误消耗 alert-2 去重键！
        nowMs += 5_000L
        val throttled = limiter.evaluateGlobal(base.copy(dedupKey = "alert-2", timestampMs = nowMs), policy, nowMs)
        assertTrue(throttled is DispatchDecision.Suppressed && throttled.reason == SuppressionReason.EVENT_THROTTLED)
        // 30s 后间隔解除，alert-2 必须放行（证明刚才没有被误写进 dedupEntries）
        nowMs += 30_000L
        assertEquals(DispatchDecision.Allow(1), limiter.evaluateGlobal(base.copy(dedupKey = "alert-2", timestampMs = nowMs), policy, nowMs))

        // 2. 时钟回拨防护：系统时间回拨到早于上次写入时刻 -> 不应永久死锁去重，应淘汰旧项并放行
        nowMs = 500_000L
        assertEquals(DispatchDecision.Allow(1), limiter.evaluateGlobal(base.copy(dedupKey = "alert-2", timestampMs = nowMs), policy, nowMs))

        // 3. 单渠道只读预检 (recordSent = false) 不消耗冷却，显式 recordChannelSent 后才生效
        assertEquals(DispatchDecision.Allow(1), limiter.evaluateChannel("Bark", base, policy, nowMs, recordSent = false))
        assertEquals(DispatchDecision.Allow(1), limiter.evaluateChannel("Bark", base, policy, nowMs + 1_000L, recordSent = false))
        limiter.recordChannelSent("Bark", nowMs + 1_000L)
        val chSup = limiter.evaluateChannel("Bark", base, policy, nowMs + 5_000L, recordSent = false)
        assertTrue(chSup is DispatchDecision.Suppressed && chSup.reason == SuppressionReason.CHANNEL_THROTTLED)

        // 4. 合并桶按 executionId 分区且单事件分支清空 coalesceGroupKey + 超容触发告警
        val coalescePolicy = UnifiedNotificationPolicyConfig(
            throttle = NotificationThrottleRule(coalesceWindowMs = 60_000L),
        )
        val evA = makeEvent(
            type = NotificationEventType.RARE_EVENT,
            taskId = "PetitCoastalFishing",
            timestampMs = nowMs,
        ).copy(executionId = "exec-A", coalesceGroupKey = "rad:A")
        val evB = evA.copy(executionId = "exec-B", coalesceGroupKey = "rad:B")
        assertTrue(limiter.evaluateGlobal(evA, coalescePolicy, nowMs) is DispatchDecision.Coalesced)
        assertTrue(limiter.evaluateGlobal(evB, coalescePolicy, nowMs) is DispatchDecision.Coalesced)

        val flushedA = limiter.flushAllCoalesced(nowMs + 1_000L, executionId = "exec-A")
        assertEquals(1, flushedA.size)
        assertEquals("exec-A", flushedA.single().mergedEvent.executionId)
        assertEquals(null, flushedA.single().mergedEvent.coalesceGroupKey)
        assertNotNull(limiter.nextCoalesceFlushAtMs("exec-B"))

        // 连续入桶 33 条触发单桶超容告警
        repeat(33) { idx ->
            limiter.evaluateGlobal(evB.copy(summary = "fish-$idx"), coalescePolicy, nowMs + idx)
        }
        assertTrue("overflow callback should have fired", overflows.isNotEmpty())
    }

    @Test
    fun templateEngine_escapesMarkdownDynamicValuesAndGuardsNonFiniteBottlenecks() {
        val nanItem = TimingBottleneckItem(
            category = "capture",
            tag = "frame_grab",
            count = 5,
            exclMs = Double.POSITIVE_INFINITY,
            avgMs = Double.NaN,
            p95Ms = Double.NaN,
        )
        val compact = nanItem.formatCompact()
        assertFalse(compact.contains("NaN"))
        assertFalse(compact.contains("Infinity"))
        assertEquals("capture/frame_grab (n=5)", compact)

        val event = makeEvent(
            type = NotificationEventType.RUN_COMPLETED,
            taskId = "PetitCoastalFishing",
            title = "Done *bold* _it_ `code` <tag>",
            summary = "Caught [Fish_1]",
        ).copy(timingSummaryOverride = "capture/grab (p95=12ms)")
        val doc = TaskNotificationTemplateEngine.render(
            event = event,
            config = NotificationTemplateConfig(
                preset = NotificationTemplatePreset.CUSTOM,
                customTitleTemplate = "{title}",
                customBodyTemplate = "{summary}\n{timing_summary}",
            ),
            zoneId = shanghai,
        )
        assertTrue("plainBody keeps unescaped text", doc.plainBody.contains("Caught [Fish_1]"))
        assertTrue("plainBody uses timingSummaryOverride", doc.plainBody.contains("capture/grab (p95=12ms)"))
        assertTrue("markdownBody escapes dynamic syntax", doc.markdownBody.contains("""Caught \[Fish\_1\]"""))
    }

    @Test
    fun `template engine expands battery placeholder when present and omits when null`() {
        assertTrue(TaskNotificationTemplateEngine.SUPPORTED_PLACEHOLDERS.contains("{battery}"))
        val withBattery = makeEvent(
            type = NotificationEventType.RUN_COMPLETED,
            taskId = "PetitCoastalFishing",
            title = "Done",
            summary = "OK",
        ).copy(batterySummary = "78% (Charging)")
        val doc = TaskNotificationTemplateEngine.render(
            event = withBattery,
            config = NotificationTemplateConfig(
                preset = NotificationTemplatePreset.CUSTOM,
                customTitleTemplate = "{title}",
                customBodyTemplate = "{summary}\nBattery: {battery}",
            ),
            zoneId = shanghai,
        )
        assertTrue(doc.plainBody.contains("Battery: 78% (Charging)"))
        assertTrue(doc.markdownBody.contains("Battery: 78% (Charging)"))
    }
}
