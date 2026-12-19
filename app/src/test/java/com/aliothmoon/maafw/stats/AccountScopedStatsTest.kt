package com.aliothmoon.maafw.stats

import com.aliothmoon.maafw.notification.NotificationReport
import com.aliothmoon.maafw.notification.NotificationReportStatus
import com.aliothmoon.maafw.notification.ReportLabels
import com.aliothmoon.maafw.runner.ParsedMetricPayload
import java.io.File
import java.nio.file.Files
import java.time.Instant
import java.time.ZoneId
import org.junit.Assert.assertEquals
import org.junit.Assert.assertFalse
import org.junit.Assert.assertNotEquals
import org.junit.Assert.assertNull
import org.junit.Assert.assertTrue
import org.junit.Test

/** 多账号分账、严格 9 位 UID 校验、加盐哈希隐私、移除账号清理、24 小时时段聚合与最近钓获单测。 */
class AccountScopedStatsTest {

    private fun tempRoot(): File =
        Files.createTempDirectory("acct_scoped_test_").toFile().apply { deleteOnExit() }

    @Test
    fun uidValidation_acceptsOnlyExactNineAsciiDigits() {
        assertTrue(AccountScopedStats.isValidGameUid("123456789"))
        assertTrue(AccountScopedStats.isValidGameUid("000000001"))

        // 截断、超长、非 ASCII、带前缀、空串均必须拒绝（对齐上游 #449 / #731）
        assertFalse(AccountScopedStats.isValidGameUid(null))
        assertFalse(AccountScopedStats.isValidGameUid(""))
        assertFalse(AccountScopedStats.isValidGameUid("12345678"))
        assertFalse(AccountScopedStats.isValidGameUid("1234567890"))
        assertFalse(AccountScopedStats.isValidGameUid("UID:123456789"))
        assertFalse(AccountScopedStats.isValidGameUid("12345678a"))
        assertFalse(AccountScopedStats.isValidGameUid("１２３４５６７８９"))
        assertFalse(AccountScopedStats.isValidGameUid("123 456 789"))
    }

    @Test
    fun privacyRedaction_plaintextUidNeverPersistedOrExposed() {
        val root = tempRoot()
        val legacyFish = File(root, "legacy_fish")
        val legacyHarvest = File(root, "legacy_harvest")
        val rawUid = "987654321"
        val switchedDirs = mutableListOf<Triple<File, File, File>>()

        val mgr = AccountScopedStats(
            statsRootDir = File(root, "accounts"),
            legacyFishingDir = legacyFish,
            legacyHarvestDir = legacyHarvest,
            onSwitchAccountDirs = { f, h, a -> switchedDirs += Triple(f, h, a) },
        )

        val key = mgr.onRawUidDetected(rawUid)
        assertTrue(AccountScopedStats.isValidAccountKey(key))
        assertTrue(key.startsWith("acct_"))
        assertEquals(21, key.length)
        assertFalse(key.contains(rawUid))

        // 同一台设备相同盐下稳定映射到同一账号键
        assertEquals(key, mgr.onRawUidDetected(rawUid))

        // 扫描磁盘所有文件，确认绝不包含明文 UID
        root.walkTopDown().filter { it.isFile }.forEach { file ->
            val content = file.readText(Charsets.UTF_8)
            assertFalse("Plaintext UID leaked into ${file.name}", content.contains(rawUid))
        }

        // 默认不设明文别名，由 UI 按 slotNumber 渲染「账号 1」，不含明文 UID
        val entry = mgr.registryState.value.accounts.first { it.accountKey == key }
        assertEquals(1, entry.slotNumber)
        assertEquals("", entry.alias)
        assertFalse(entry.alias.contains(rawUid))
        assertTrue(switchedDirs.isNotEmpty())
    }

    @Test
    fun unrecognizedUid_refusesToHijackActiveAccountOrPersistUnrecognized() {
        val root = tempRoot()
        val mgr = AccountScopedStats(
            statsRootDir = File(root, "accounts"),
            legacyFishingDir = File(root, "legacy_fish"),
            legacyHarvestDir = File(root, "legacy_harvest"),
        )

        // 先注册一个合法账号
        val validKey = mgr.onRawUidDetected("111222333")
        assertEquals(validKey, mgr.registryState.value.activeAccountKey)

        // 收到被截断的 8 位 UID 或空 UID，严禁切到 unrecognized，保持原有效账号不变
        assertEquals(validKey, mgr.onRawUidDetected("11122233"))
        assertEquals(validKey, mgr.onRawUidDetected(""))

        // 通过 Metric 通道上报 truncated / MalformedOrTruncated 事件同样绝不劫持活跃目录
        mgr.onMetric(
            ParsedMetricPayload(
                phase = AccountScopedStats.PHASE_ACCOUNT_UID,
                extras = mapOf("status" to "truncated"),
            ),
        )
        mgr.onMetric(
            ParsedMetricPayload(
                phase = AccountScopedStats.PHASE_ACCOUNT_UID,
                extras = mapOf("status" to "MalformedOrTruncated"),
            ),
        )
        assertEquals(validKey, mgr.registryState.value.activeAccountKey)
        assertFalse(mgr.registryState.value.hasUnrecognizedData)
    }

    @Test
    fun removeAccount_cleansAllScopedDirsAndUpdatesIndex() {
        val root = tempRoot()
        val mgr = AccountScopedStats(
            statsRootDir = File(root, "accounts"),
            legacyFishingDir = File(root, "legacy_fish"),
            legacyHarvestDir = File(root, "legacy_harvest"),
        )

        val key1 = mgr.onRawUidDetected("100000001")
        val key2 = mgr.onRawUidDetected("200000002")
        assertNotEquals(key1, key2)

        // 写入模拟分账数据（钓鱼、采集、图鉴）
        val fishFile = File(mgr.fishingDirFor(key1), "fishing_stats.json").apply { parentFile?.mkdirs(); writeText("{}") }
        val harvestFile = File(mgr.harvestDirFor(key1), "harvest_stats.json").apply { parentFile?.mkdirs(); writeText("{}") }
        val albumFile = File(mgr.albumDirFor(key1), "album_progress.json").apply { parentFile?.mkdirs(); writeText("{}") }
        assertTrue(fishFile.exists() && harvestFile.exists() && albumFile.exists())

        // 默认桶不可移除
        assertFalse(mgr.removeAccount(AccountScopedStats.DEFAULT_ACCOUNT_KEY))

        // 移除 key1 后目录彻底清空且索引不含 key1
        assertTrue(mgr.removeAccount(key1))
        assertFalse(fishFile.exists())
        assertFalse(harvestFile.exists())
        assertFalse(albumFile.exists())
        assertFalse(mgr.registryState.value.accounts.any { it.accountKey == key1 })
        assertTrue(mgr.registryState.value.accounts.any { it.accountKey == key2 })
    }

    @Test
    fun multiAccountToggle_disablesIsolationAndRoutesToLegacyDirs() {
        val root = tempRoot()
        val legacyFish = File(root, "legacy_fish")
        val legacyHarvest = File(root, "legacy_harvest")
        var lastSwitchedFishing: File? = null

        val mgr = AccountScopedStats(
            statsRootDir = File(root, "accounts"),
            legacyFishingDir = legacyFish,
            legacyHarvestDir = legacyHarvest,
            onSwitchAccountDirs = { f, _, _ -> lastSwitchedFishing = f },
        )

        assertTrue(mgr.registryState.value.multiAccountEnabled)
        val acctKey = mgr.onRawUidDetected("333444555")
        assertTrue(lastSwitchedFishing?.absolutePath?.contains(acctKey) == true)

        // 关闭多账号统计开关后，立即回切到 legacy 单账本目录
        mgr.setMultiAccountEnabled(false)
        assertFalse(mgr.registryState.value.multiAccountEnabled)
        assertEquals(legacyFish.absolutePath, lastSwitchedFishing?.absolutePath)

        // 重新打开并重新选择该账号后恢复分账目录
        mgr.setMultiAccountEnabled(true)
        assertTrue(mgr.registryState.value.multiAccountEnabled)
        assertTrue(mgr.selectAccount(acctKey))
        assertTrue(lastSwitchedFishing?.absolutePath?.contains(acctKey) == true)
    }

    @Test
    fun hourlyAggregationAndLastCatch_tracksBestHourAndNotificationLine() {
        val root = tempRoot()
        val zone = ZoneId.of("Asia/Shanghai")
        // 2026-06-15 14:30:00 +08:00
        var nowMs = Instant.parse("2026-06-15T06:30:00Z").toEpochMilli()

        val mgr = AccountScopedStats(
            statsRootDir = File(root, "accounts"),
            legacyFishingDir = File(root, "legacy_fish"),
            legacyHarvestDir = File(root, "legacy_harvest"),
            clock = { nowMs },
            zoneId = zone,
        )

        // 14 点钓到 3 条，20 点钓到 1 条
        repeat(3) { idx ->
            mgr.onMetric(
                ParsedMetricPayload(
                    phase = FishingStatsStore.PHASE_CATCH,
                    extras = mapOf("species" to "锦鲤$idx", "rarity" to "gold"),
                ),
            )
            nowMs += 10_000L
        }
        nowMs = Instant.parse("2026-06-15T12:15:00Z").toEpochMilli() // 20:15 +08:00
        mgr.onMetric(
            ParsedMetricPayload(
                phase = FishingStatsStore.PHASE_CATCH,
                extras = mapOf("species" to "蓝鳍金枪鱼", "rarity" to "purple", "radiant" to "1"),
            ),
        )

        val hourly = mgr.hourlyState.value
        assertEquals(3, hourly.hourlyCounts[14])
        assertEquals(1, hourly.hourlyCounts[20])
        assertEquals(14, hourly.bestHour)
        assertEquals(3, hourly.bestHourCount)
        assertEquals("蓝鳍金枪鱼", hourly.lastCatch?.fishName)
        assertEquals(
            FishRarityCatalog.resolveRarity("蓝鳍金枪鱼", "purple").wire,
            hourly.lastCatch?.rarity,
        )
        assertTrue(hourly.lastCatch?.isRadiant == true)

        // 验证通知报告格式化包含最近钓获行
        val report = NotificationReport(
            status = NotificationReportStatus.SUCCESS,
            title = "钓鱼完成",
            summary = "已结束",
            fishingSummary = NotificationReport.FishingSummary(
                durationSecs = 600,
                catches = 4,
                lastCatchName = hourly.lastCatch?.fishName,
            ),
            labels = ReportLabels(fieldFishingLastCatch = "最近钓获"),
        )
        val (_, body) = report.toPlainText(zone)
        assertTrue(body.contains("最近钓获: 蓝鳍金枪鱼"))
    }

    @Test
    fun renameAccount_updatesAliasAndRejectsBlank() {
        val root = tempRoot()
        val mgr = AccountScopedStats(
            statsRootDir = File(root, "accounts"),
            legacyFishingDir = File(root, "legacy_fish"),
            legacyHarvestDir = File(root, "legacy_harvest"),
        )
        val key = mgr.onRawUidDetected("555666777")
        assertTrue(mgr.renameAccount(key, "主号-海边"))
        assertEquals("主号-海边", mgr.registryState.value.accounts.first { it.accountKey == key }.alias)

        // 重启后持久化仍生效
        val reloaded = AccountScopedStats(
            statsRootDir = File(root, "accounts"),
            legacyFishingDir = File(root, "legacy_fish"),
            legacyHarvestDir = File(root, "legacy_harvest"),
        )
        assertEquals("主号-海边", reloaded.registryState.value.accounts.first { it.accountKey == key }.alias)
        // 传入空白恢复默认槽位展示（alias 清空）
        assertTrue(reloaded.renameAccount(key, "   "))
        assertEquals("", reloaded.registryState.value.accounts.first { it.accountKey == key }.alias)
        assertNull(reloaded.hourlyState.value.bestHour)
    }

    @Test
    fun accountUidMetric_acceptsCanonicalAndLegacyPhaseAndExposesSaltFile() {
        val root = tempRoot()
        val mgr = AccountScopedStats(
            statsRootDir = File(root, "accounts"),
            legacyFishingDir = File(root, "legacy_fish"),
            legacyHarvestDir = File(root, "legacy_harvest"),
        )
        val saltFile = mgr.ensureSaltFile()!!
        assertTrue(saltFile.exists())
        assertEquals(64, saltFile.readText(Charsets.UTF_8).trim().length)

        val hashed = AccountScopedStats.computeSaltedAccountKey("123456789", saltFile.readText(Charsets.UTF_8).trim())
        mgr.onMetric(
            ParsedMetricPayload(
                phase = "account_uid",
                extras = mapOf("account_hash" to hashed, "status" to "ok"),
            ),
        )
        assertEquals(hashed, mgr.registryState.value.activeAccountKey)

        // 兼容旧 phase 名 account_uid_detected：遇到截断状态绝不劫持原有效账号
        mgr.onMetric(
            ParsedMetricPayload(
                phase = AccountScopedStats.PHASE_ACCOUNT_UID_LEGACY,
                extras = mapOf("status" to "truncated"),
            ),
        )
        assertEquals(hashed, mgr.registryState.value.activeAccountKey)
    }

    @Test
    fun fishCatchMetric_usesCatalogCanonicalNameAndToastRarity() {
        val root = tempRoot()
        val mgr = AccountScopedStats(
            statsRootDir = File(root, "accounts"),
            legacyFishingDir = File(root, "legacy_fish"),
            legacyHarvestDir = File(root, "legacy_harvest"),
        )
        mgr.onMetric(
            ParsedMetricPayload(
                phase = FishingStatsStore.PHASE_CATCH,
                extras = mapOf("species" to "锦鲤", "toast_rarity" to "gold", "rarity" to "unknown"),
            ),
        )
        val last = mgr.hourlyState.value.lastCatch
        assertEquals("gold", last?.rarity)
        assertEquals(FishRarityCatalog.canonicalDisplayName("锦鲤"), last?.fishName)
    }

    @Test
    fun manualSelectAndRemoveActiveAccount_blockedWhileRunActive() {
        val root = tempRoot()
        var running = false
        var switchCount = 0
        val mgr = AccountScopedStats(
            statsRootDir = File(root, "accounts"),
            legacyFishingDir = File(root, "legacy_fish"),
            legacyHarvestDir = File(root, "legacy_harvest"),
            isRunActive = { running },
            onSwitchAccountDirs = { _, _, _ -> switchCount += 1 },
        )
        val key1 = mgr.onRawUidDetected("111111111")
        val key2 = mgr.onRawUidDetected("222222222")
        assertTrue(mgr.selectAccount(key1))
        val switchesBefore = switchCount

        running = true
        assertFalse(mgr.selectAccount(key2))
        assertEquals(key1, mgr.registryState.value.activeAccountKey)
        assertEquals(switchesBefore, switchCount)
        assertFalse(mgr.removeAccount(key1))
        assertEquals(2, mgr.registryState.value.accounts.size)

        // 停止运行后恢复手动切换与删除
        running = false
        assertTrue(mgr.selectAccount(key2))
        assertEquals(key2, mgr.registryState.value.activeAccountKey)
        assertTrue(mgr.removeAccount(key1))
        assertEquals(1, mgr.registryState.value.accounts.size)
    }
}
