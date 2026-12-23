package com.aliothmoon.maafw.stats

import androidx.compose.ui.graphics.ImageBitmap
import com.aliothmoon.maafw.notification.NotificationReport
import com.aliothmoon.maafw.notification.NotificationReportStatus
import com.aliothmoon.maafw.notification.ReportLabels
import com.aliothmoon.maafw.runner.ParsedMetricPayload
import io.mockk.mockk
import java.io.File
import java.nio.file.Files
import java.time.Instant
import java.time.ZoneId
import kotlinx.coroutines.CompletableDeferred
import kotlinx.coroutines.async
import kotlinx.coroutines.runBlocking
import org.junit.Assert.assertArrayEquals
import org.junit.Assert.assertEquals
import org.junit.Assert.assertFalse
import org.junit.Assert.assertNotEquals
import org.junit.Assert.assertNull
import org.junit.Assert.assertSame
import org.junit.Assert.assertTrue
import org.junit.Test

/** 多账号分账、严格 9 位 UID 校验、加盐哈希隐私、移除账号清理、24 小时时段聚合与最近钓获单测。 */
class AccountScopedStatsTest {

    private fun tempRoot(): File =
        Files.createTempDirectory("acct_scoped_test_").toFile().apply { deleteOnExit() }

    private fun makePngBytes(width: Int, height: Int, tag: Int = 1): ByteArray = byteArrayOf(
        0x89.toByte(), 0x50, 0x4E, 0x47, 0x0D, 0x0A, 0x1A, 0x0A,
        0x00, 0x00, 0x00, 0x0D,
        0x49, 0x48, 0x44, 0x52, // IHDR
        ((width ushr 24) and 0xFF).toByte(),
        ((width ushr 16) and 0xFF).toByte(),
        ((width ushr 8) and 0xFF).toByte(),
        (width and 0xFF).toByte(),
        ((height ushr 24) and 0xFF).toByte(),
        ((height ushr 16) and 0xFF).toByte(),
        ((height ushr 8) and 0xFF).toByte(),
        (height and 0xFF).toByte(),
        0x08, 0x06, 0x00, 0x00, 0x00, tag.toByte(),
    )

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

    @Test
    fun updateAccountProfile_persistsMetadataAcrossReloadAndAllowsEditDuringRun() {
        val root = tempRoot()
        val statsRoot = File(root, "accounts")
        var running = false
        val mgr = AccountScopedStats(
            statsRootDir = statsRoot,
            legacyFishingDir = File(root, "legacy_fish"),
            legacyHarvestDir = File(root, "legacy_harvest"),
            isRunActive = { running },
        )
        val key = mgr.onRawUidDetected("777888999")

        // 运行期也允许编辑账号名称与头像，不修改账本统计
        running = true
        assertTrue(
            mgr.updateAccountProfile(
                accountKey = key,
                newAlias = "  星布主号  ",
                avatarFileName = AccountScopedStats.AVATAR_FILE_NAME,
                avatarIconName = "蓝鳍金枪鱼",
                avatarToken = 1_766_390_400_000L,
            ),
        )

        val updated = mgr.registryState.value.accounts.first { it.accountKey == key }
        assertEquals("星布主号", updated.alias)
        assertEquals(AccountScopedStats.AVATAR_FILE_NAME, updated.avatarFileName)
        assertEquals("蓝鳍金枪鱼", updated.avatarIconName)
        assertEquals(1_766_390_400_000L, updated.avatarToken)

        // 重建实例加载磁盘索引，确认所有头像与名称字段无损恢复
        val reloaded = AccountScopedStats(
            statsRootDir = statsRoot,
            legacyFishingDir = File(root, "legacy_fish"),
            legacyHarvestDir = File(root, "legacy_harvest"),
        )
        val restored = reloaded.registryState.value.accounts.first { it.accountKey == key }
        assertEquals(updated, restored)
    }

    @Test
    fun updateAccountProfile_rejectsUnsafeAvatarFileNameAndSanitizesTamperedIndex() {
        val root = tempRoot()
        val statsRoot = File(root, "accounts")
        val mgr = AccountScopedStats(
            statsRootDir = statsRoot,
            legacyFishingDir = File(root, "legacy_fish"),
            legacyHarvestDir = File(root, "legacy_harvest"),
        )
        val key = mgr.onRawUidDetected("123123123")
        assertTrue(mgr.updateAccountProfile(key, "初始名", "", "草莓", 10L))

        // 非法 avatarFileName 与非法 accountKey 均必须拒绝且保持原条目不变
        for (badFile in listOf("../evil.png", "sub/avatar.png", "avatar.jpg", "..\\evil.png")) {
            assertFalse(
                "Must reject unsafe avatarFileName=$badFile",
                mgr.updateAccountProfile(key, "被篡改", badFile, "", 20L),
            )
        }
        assertFalse(mgr.updateAccountProfile(AccountScopedStats.DEFAULT_ACCOUNT_KEY, "x", "", "", 0L))
        assertFalse(mgr.updateAccountProfile("../acct_0123456789abcdef", "x", "", "", 0L))
        assertNull(mgr.accountAvatarFile(AccountScopedStats.DEFAULT_ACCOUNT_KEY))
        assertNull(mgr.accountAvatarFile(AccountScopedStats.UNRECOGNIZED_ACCOUNT_KEY))
        assertNull(mgr.accountAvatarFile("../evil"))

        val untouched = mgr.registryState.value.accounts.first { it.accountKey == key }
        assertEquals("初始名", untouched.alias)
        assertEquals("", untouched.avatarFileName)
        assertEquals("草莓", untouched.avatarIconName)
        assertEquals(10L, untouched.avatarToken)

        // 手工篡改磁盘 account_index.json 注入路径穿越与超长图标名：重加载时必须安全清理
        val longIcon = "a".repeat(80)
        val tamperedJson = """
            {
              "schemaVersion": 1,
              "multiAccountEnabled": true,
              "activeAccountKey": "$key",
              "nextSlotNumber": 2,
              "accounts": [
                {
                  "accountKey": "$key",
                  "slotNumber": 1,
                  "alias": "初始名",
                  "createdAtMs": 100,
                  "lastSeenAtMs": 200,
                  "avatarFileName": "../evil.png",
                  "avatarIconName": "$longIcon",
                  "avatarToken": -5
                }
              ]
            }
        """.trimIndent()
        File(statsRoot, AccountScopedStats.INDEX_FILE_NAME).writeText(tamperedJson, Charsets.UTF_8)
        File(statsRoot, "${AccountScopedStats.INDEX_FILE_NAME}.bak").delete()

        val reloaded = AccountScopedStats(
            statsRootDir = statsRoot,
            legacyFishingDir = File(root, "legacy_fish"),
            legacyHarvestDir = File(root, "legacy_harvest"),
        )
        val sanitized = reloaded.registryState.value.accounts.first { it.accountKey == key }
        assertEquals("", sanitized.avatarFileName)
        assertEquals(AccountScopedStats.MAX_AVATAR_ICON_NAME_LENGTH, sanitized.avatarIconName.length)
        assertEquals(0L, sanitized.avatarToken)
    }

    @Test
    fun updateAccountProfile_deletesOldAvatarWhenSwitchingToPresetOrDefault_andRemoveAccountDeletesAvatar() {
        val root = tempRoot()
        val mgr = AccountScopedStats(
            statsRootDir = File(root, "accounts"),
            legacyFishingDir = File(root, "legacy_fish"),
            legacyHarvestDir = File(root, "legacy_harvest"),
        )
        val key = mgr.onRawUidDetected("456456456")
        val avatarFile = mgr.accountAvatarFile(key)!!
        val validPng = makePngBytes(width = 256, height = 256, tag = 1)

        // 暂存 PNG 经 commitStagedAvatar 原子写入并清理暂存文件
        val staged1 = File(root, "staged_1.png").apply { writeBytes(validPng) }
        assertTrue(AccountAvatarStore.commitStagedAvatar(staged1, avatarFile))
        assertFalse(staged1.exists())
        assertTrue(avatarFile.isFile)
        assertTrue(mgr.updateAccountProfile(key, "测试号", AccountScopedStats.AVATAR_FILE_NAME, "", 101L))

        // 切回内置预设图标后自动删除旧 avatar.png
        assertTrue(mgr.updateAccountProfile(key, "测试号", "", "黄雏菊", 101L))
        assertFalse(avatarFile.exists())

        // 再次提交头像后恢复默认，旧 avatar.png 再次被删除
        val staged2 = File(root, "staged_2.png").apply { writeBytes(validPng) }
        assertTrue(AccountAvatarStore.commitStagedAvatar(staged2, avatarFile))
        assertTrue(mgr.updateAccountProfile(key, "测试号", AccountScopedStats.AVATAR_FILE_NAME, "", 202L))
        assertTrue(avatarFile.isFile)
        assertTrue(mgr.updateAccountProfile(key, "测试号", "", "", 202L))
        assertFalse(avatarFile.exists())

        // 再次提交头像后移除账号，确认账号目录及 avatar.png 一并被彻底清理
        val staged3 = File(root, "staged_3.png").apply { writeBytes(validPng) }
        assertTrue(AccountAvatarStore.commitStagedAvatar(staged3, avatarFile))
        assertTrue(mgr.updateAccountProfile(key, "测试号", AccountScopedStats.AVATAR_FILE_NAME, "", 303L))
        assertTrue(avatarFile.isFile)
        assertTrue(mgr.removeAccount(key))
        assertFalse(avatarFile.exists())

        // 非 PNG 伪造暂存文件必须被 commitStagedAvatar 拒绝
        val fakeStaged = File(root, "fake.png").apply { writeText("not a png") }
        assertFalse(AccountAvatarStore.commitStagedAvatar(fakeStaged, avatarFile))
        assertFalse(avatarFile.exists())
        assertEquals(8, AccountAvatarStore.computeInSampleSize(4000, 3000))
        assertEquals(1, AccountAvatarStore.computeInSampleSize(256, 256))
    }

    @Test
    fun legacyAccountIndexWithoutAvatarFields_deserializesBackwardCompatibly() {
        val root = tempRoot()
        val statsRoot = File(root, "accounts").apply { mkdirs() }
        val key = "acct_0123456789abcdef"
        val legacyIndexJson = """
            {
              "schemaVersion": 1,
              "multiAccountEnabled": true,
              "activeAccountKey": "$key",
              "nextSlotNumber": 2,
              "accounts": [
                {
                  "accountKey": "$key",
                  "slotNumber": 1,
                  "alias": "旧版大号",
                  "createdAtMs": 1000,
                  "lastSeenAtMs": 2000
                }
              ]
            }
        """.trimIndent()
        File(statsRoot, AccountScopedStats.INDEX_FILE_NAME).writeText(legacyIndexJson, Charsets.UTF_8)

        val mgr = AccountScopedStats(
            statsRootDir = statsRoot,
            legacyFishingDir = File(root, "legacy_fish"),
            legacyHarvestDir = File(root, "legacy_harvest"),
        )
        val entry = mgr.registryState.value.accounts.single()
        assertEquals(key, entry.accountKey)
        assertEquals("旧版大号", entry.alias)
        assertEquals("", entry.avatarFileName)
        assertEquals("", entry.avatarIconName)
        assertEquals(0L, entry.avatarToken)
    }

    @Test
    fun commitStagedAvatarTransactionally_rollsBackDestAndPreservesStagedOnFailure() {
        val root = tempRoot()
        val destFile = File(root, "accounts/acct_0123456789abcdef/avatar.png")
        val oldPng = makePngBytes(256, 256, tag = 0x11)
        val newPng = makePngBytes(256, 256, tag = 0x22)

        // 场景 1：原本不存在 avatar.png，profile 落盘失败 -> 删除新建孤儿文件并保留 staged 文件可供重试
        val stagedNew = File(root, "staged_new.png").apply { writeBytes(newPng) }
        assertFalse(
            AccountAvatarStore.commitStagedAvatarTransactionally(stagedNew, destFile) { false },
        )
        assertFalse("Orphan destination file must be deleted on rollback", destFile.exists())
        assertTrue("Staged file must stay intact for retry on failure", stagedNew.isFile)

        // 重试成功后目标落盘且暂存文件被清理
        assertTrue(
            AccountAvatarStore.commitStagedAvatarTransactionally(stagedNew, destFile) { true },
        )
        assertArrayEquals(newPng, destFile.readBytes())
        assertFalse("Staged file must be cleaned up after successful commit", stagedNew.exists())

        // 场景 2：原本已有旧 avatar.png，profile 落盘失败 -> 无损恢复旧图字节并保留 staged 文件
        destFile.writeBytes(oldPng)
        val stagedReplace = File(root, "staged_replace.png").apply { writeBytes(newPng) }
        assertFalse(
            AccountAvatarStore.commitStagedAvatarTransactionally(stagedReplace, destFile) { false },
        )
        assertTrue(destFile.isFile)
        assertArrayEquals("Previous avatar bytes must be restored on rollback", oldPng, destFile.readBytes())
        assertTrue("Staged file must remain intact after rollback", stagedReplace.isFile)

        // 再次重试成功覆盖并清理暂存文件
        assertTrue(
            AccountAvatarStore.commitStagedAvatarTransactionally(stagedReplace, destFile) { true },
        )
        assertArrayEquals(newPng, destFile.readBytes())
        assertFalse(stagedReplace.exists())
    }

    @Test
    fun accountAvatarStore_rejectsPngDecompressionBombIhdrDimensionsAndMatchesBackupLimit() {
        val root = tempRoot()
        val destFile = File(root, "avatar.png")
        assertEquals(2L * 1024L * 1024L, AccountAvatarStore.MAX_COMMIT_AVATAR_BYTES)

        val bomb16k = makePngBytes(16384, 16384)
        val over4k = makePngBytes(4097, 256)
        val zeroDim = makePngBytes(0, 256)
        val truncated = byteArrayOf(0x89.toByte(), 0x50, 0x4E, 0x47, 0x0D, 0x0A, 0x1A, 0x0A, 0, 0, 0, 13)
        val badChunkType = makePngBytes(256, 256).apply {
            this[12] = 'X'.code.toByte()
        }

        for (badBytes in listOf(bomb16k, over4k, zeroDim, truncated, badChunkType)) {
            assertFalse(AccountAvatarStore.hasValidPngIhdrBytes(badBytes))
            val staged = File(root, "bad_${badBytes.size}_${badBytes.hashCode()}.png").apply { writeBytes(badBytes) }
            assertFalse(AccountAvatarStore.commitStagedAvatar(staged, destFile))
            assertFalse(destFile.exists())
        }

        assertTrue(AccountAvatarStore.hasValidPngIhdrBytes(makePngBytes(4096, 4096)))
    }

    @Test
    fun loadAvatarBitmap_preventsStaleWriteBackAfterEvictOrClear() = runBlocking {
        AccountAvatarStore.clearMemoryCache()
        val root = tempRoot()
        val dummyFile = File(root, "avatar.png").apply { writeBytes(makePngBytes(256, 256)) }
        val acctKey = "acct_0123456789abcdef"
        val cacheKey = AccountAvatarStore.cacheKeyFor(acctKey, AccountScopedStats.AVATAR_FILE_NAME, 1L)
        val staleBitmap = mockk<ImageBitmap>(relaxed = true)
        val freshBitmap = mockk<ImageBitmap>(relaxed = true)

        // 1) 解码期间发生 evictAccount() -> 陈旧解码结果绝不回写缓存
        val decodeStarted1 = CompletableDeferred<Unit>()
        val releaseDecode1 = CompletableDeferred<Unit>()
        val job1 = async {
            AccountAvatarStore.loadAvatarBitmapInternal(dummyFile, cacheKey) {
                decodeStarted1.complete(Unit)
                releaseDecode1.await()
                staleBitmap
            }
        }
        decodeStarted1.await()
        AccountAvatarStore.evictAccount(acctKey)
        releaseDecode1.complete(Unit)
        assertSame(staleBitmap, job1.await())
        assertNull("Stale decode must not repopulate cache after evictAccount()", AccountAvatarStore.getCachedAvatarBitmap(cacheKey))

        // 2) 解码期间发生 clearMemoryCache() -> 陈旧解码结果绝不回写缓存
        val decodeStarted2 = CompletableDeferred<Unit>()
        val releaseDecode2 = CompletableDeferred<Unit>()
        val job2 = async {
            AccountAvatarStore.loadAvatarBitmapInternal(dummyFile, cacheKey) {
                decodeStarted2.complete(Unit)
                releaseDecode2.await()
                staleBitmap
            }
        }
        decodeStarted2.await()
        AccountAvatarStore.clearMemoryCache()
        releaseDecode2.complete(Unit)
        assertSame(staleBitmap, job2.await())
        assertNull("Stale decode must not repopulate cache after clearMemoryCache()", AccountAvatarStore.getCachedAvatarBitmap(cacheKey))

        // 3) 无并发驱逐时正常缓存并命中
        val loaded = AccountAvatarStore.loadAvatarBitmapInternal(dummyFile, cacheKey) { freshBitmap }
        assertSame(freshBitmap, loaded)
        assertSame(freshBitmap, AccountAvatarStore.getCachedAvatarBitmap(cacheKey))
        AccountAvatarStore.clearMemoryCache()
    }
}
