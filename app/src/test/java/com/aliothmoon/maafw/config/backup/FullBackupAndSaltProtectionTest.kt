package com.aliothmoon.maafw.config.backup

import android.content.ContentResolver
import android.content.Context
import android.net.Uri
import com.aliothmoon.maafw.config.InMemoryUserConfigurationStore
import com.aliothmoon.maafw.constant.AppPaths
import com.aliothmoon.maafw.cooking.ALL_FISH_RESERVE_KEY
import com.aliothmoon.maafw.cooking.COOKING_KEEP_ALL
import com.aliothmoon.maafw.cooking.CookingBackpackStore
import com.aliothmoon.maafw.cooking.IngredientGroup
import com.aliothmoon.maafw.cooking.IngredientGroupItem
import com.aliothmoon.maafw.cooking.IngredientReserveRule
import com.aliothmoon.maafw.domain.RunConfiguration
import com.aliothmoon.maafw.domain.RunConfigurationId
import com.aliothmoon.maafw.domain.UserConfiguration
import com.aliothmoon.maafw.project.FakeProjectRepository
import com.aliothmoon.maafw.project.PiInstaller
import com.aliothmoon.maafw.project.PiPackage
import com.aliothmoon.maafw.project.ProjectState
import com.aliothmoon.maafw.project.ResourcePackManager
import com.aliothmoon.maafw.runner.RunnerPort
import com.aliothmoon.maafw.runner.RunnerState
import com.aliothmoon.maafw.schedule.ScheduleAlarmManager
import com.aliothmoon.maafw.schedule.ScheduleStrategyStore
import com.aliothmoon.maafw.settings.AppSettingsManager
import com.aliothmoon.maafw.stats.FishingLedgerFile
import com.aliothmoon.maafw.stats.FishingStatsJson
import io.github.huanxin886.petitmeow.core.storage.AtomicFileStore
import io.github.huanxin886.petitmeow.core.storage.StorageErrorCode
import io.github.huanxin886.petitmeow.core.storage.StorageLayout
import io.mockk.coEvery
import io.mockk.every
import io.mockk.just
import io.mockk.mockk
import io.mockk.mockkObject
import io.mockk.runs
import io.mockk.unmockkObject
import java.io.ByteArrayInputStream
import java.io.ByteArrayOutputStream
import java.io.File
import java.io.IOException
import java.io.InputStream
import java.nio.file.Files
import java.util.zip.ZipEntry
import java.util.zip.ZipOutputStream
import kotlinx.coroutines.flow.MutableStateFlow
import kotlinx.coroutines.test.runTest
import kotlinx.serialization.json.Json
import kotlinx.serialization.json.int
import kotlinx.serialization.json.jsonObject
import kotlinx.serialization.json.jsonPrimitive
import org.junit.After
import org.junit.Assert.assertEquals
import org.junit.Assert.assertFalse
import org.junit.Assert.assertTrue
import org.junit.Assert.fail
import org.junit.Test

/** `PiInstaller` 保护 `account_salt.bin`、XML 隐私排除规则与一键全量备份/恢复故障注入单测。 */
class FullBackupAndSaltProtectionTest {

    @After
    fun tearDown() {
        runCatching { unmockkObject(AppPaths) }
    }

    private fun tempDir(prefix: String): File = Files.createTempDirectory(prefix).toFile()

    private fun makeZip(entries: Map<String, String>): ByteArray {
        val bos = ByteArrayOutputStream()
        ZipOutputStream(bos).use { zos ->
            entries.forEach { (name, text) ->
                zos.putNextEntry(ZipEntry(name))
                zos.write(text.toByteArray(Charsets.UTF_8))
                zos.closeEntry()
            }
        }
        return bos.toByteArray()
    }

    private fun zipPackage(entries: Map<String, String>): PiPackage {
        val bytes = makeZip(entries)
        return object : PiPackage {
            override fun manifest(): List<String> = emptyList()
            override fun open(path: String): InputStream = error("unused")
            override fun openArchive(): InputStream = ByteArrayInputStream(bytes)
        }
    }

    @Test
    fun piInstaller_protectsAccountSaltDuringReinstallUpgradeAndCustomPackImport() {
        val base = tempDir("pi-salt-protect-")
        try {
            mockkObject(AppPaths)
            every { AppPaths.ROOT } returns base

            val installerV1 = PiInstaller(
                zipPackage(mapOf("interface.json" to """{"interface_version":2,"v":"1"}""")),
                versionCode = 1,
            )
            val piRoot = installerV1.ensureInstalled()
            val expectedSalt = "0123456789abcdef0123456789abcdef0123456789abcdef0123456789abcdef"
            val salt = File(piRoot, "account_salt.bin").apply { writeText(expectedSalt, Charsets.UTF_8) }

            installerV1.reinstall()
            assertTrue("account_salt.bin must survive reinstall", salt.isFile)
            assertEquals(expectedSalt, salt.readText(Charsets.UTF_8))

            val installerV2 = PiInstaller(
                zipPackage(
                    mapOf(
                        "interface.json" to """{"interface_version":2,"v":"2"}""",
                        "account_salt.bin" to "tampered-salt",
                    ),
                ),
                versionCode = 2,
            )
            installerV2.ensureInstalled()
            assertEquals(expectedSalt, salt.readText(Charsets.UTF_8))

            val customZip = makeZip(
                mapOf(
                    "interface.json" to """{"interface_version":2,"v":"custom"}""",
                    "account_salt.bin" to "evil-custom-salt",
                ),
            )
            ResourcePackManager.importFromStream(ByteArrayInputStream(customZip), versionCode = 2, baseDir = base)
            assertTrue(salt.isFile)
            assertEquals(expectedSalt, salt.readText(Charsets.UTF_8))
        } finally {
            base.deleteRecursively()
        }
    }

    @Test
    fun backupXmlRules_excludeWeChatSecrets() {
        val xmlDir = listOf(File("src/main/res/xml"), File("app/src/main/res/xml"))
            .firstOrNull { it.isDirectory }
            ?: error("Could not locate app/src/main/res/xml")

        val backupRules = File(xmlDir, "backup_rules.xml").readText(Charsets.UTF_8)
        assertTrue(backupRules.contains("""<exclude domain="sharedpref" path="petit_wechat_secrets.xml" />"""))

        val extractionRules = File(xmlDir, "data_extraction_rules.xml").readText(Charsets.UTF_8)
        assertEquals(2, Regex("""petit_wechat_secrets\.xml""").findAll(extractionRules).count())
    }

    @Test
    fun configBackupService_fullBackupRoundTrip_rollbackPreservesOriginalFiles_andRejectsUnsafePaths() = runTest {
        val srcRoot = tempDir("backup-src-")
        val dstRoot = tempDir("backup-dst-")
        try {
            val srcLayout = StorageLayout(externalRoot = srcRoot)
            val dstLayout = StorageLayout(externalRoot = dstRoot)

            val fishPayload = """{"schemaVersion":1,"updatedAtMs":100,"sessions":[{"sessionId":"bk1","dayKey":"2026-12-12","mode":"spot","startedAtMs":10,"updatedAtMs":20,"catches":7}]}"""
            val calibProfilePayload = """{"schemaVersion":1,"name":"1280x720","points":{},"rois":{}}"""
            val castCalibPayload = """{"schema_version":1,"entries":{"v034_classic:1280x720":{"kx":1.7,"ky":1.6}}}"""
            val islandOverridePayload = """{"island_id":"island_alpha","revision":3}"""
            val secretSalt = "super_secret_local_salt_never_export_0123456789abcdef"

            AtomicFileStore.writeTextAtomic(File(srcLayout.legacyFishingStatsDir, "ledger.json"), fishPayload)
            AtomicFileStore.writeTextAtomic(File(srcLayout.calibrationProfilesDir, "1280x720.json"), calibProfilePayload)
            AtomicFileStore.writeTextAtomic(srcLayout.castCalibrationFile, castCalibPayload)
            AtomicFileStore.writeTextAtomic(File(File(srcLayout.islandsCacheDir, "island_alpha"), "user_overrides.json"), islandOverridePayload)
            AtomicFileStore.writeTextAtomic(srcLayout.accountSaltFile, secretSalt)

            val configId = RunConfigurationId("c_full")
            val initialConfig = UserConfiguration(
                initialized = true,
                configurations = listOf(RunConfiguration(configId, "主方案")),
                activeConfigurationId = configId,
            )
            val srcStore = InMemoryUserConfigurationStore(initialConfig)
            val scheduleStore = mockk<ScheduleStrategyStore> {
                every { isLoaded } returns MutableStateFlow(true)
                every { strategies } returns MutableStateFlow(emptyList())
                coEvery { replaceAll(any()) } just runs
            }
            val alarms = mockk<ScheduleAlarmManager>(relaxed = true)
            val appSettings = mockk<AppSettingsManager> {
                coEvery { portableSettings() } returns mapOf("theme" to "dark")
                coEvery { importPortableSettings(any()) } just runs
            }
            val project = FakeProjectRepository(ProjectState.Ready(BackupFixtures.definition, emptyList()))
            val runner = mockk<RunnerPort> { every { state } returns MutableStateFlow(RunnerState()) }

            val exportedBytes = ByteArrayOutputStream()
            val exportUri = mockk<Uri>()
            val resolver = mockk<ContentResolver>(relaxed = true) {
                every { openOutputStream(exportUri, "wt") } returns exportedBytes
            }
            val context = mockk<Context> { every { contentResolver } returns resolver }

            val exportService = ConfigBackupService(
                context = context,
                configurationStore = srcStore,
                scheduleStore = scheduleStore,
                alarms = alarms,
                appSettings = appSettings,
                projectRepository = project,
                runnerPort = runner,
                storeReadyTimeoutMs = 50,
                storageLayoutProvider = { srcLayout },
            )

            val exportRes = exportService.exportDetailed(exportUri, includeFullData = true)
            assertTrue("Expected Success export, got $exportRes", exportRes is ConfigExportResult.Success)
            assertTrue((exportRes as ConfigExportResult.Success).displayName.contains("full-backup"))

            val exportedJson = exportedBytes.toString(Charsets.UTF_8.name())
            assertFalse("Local account_salt.bin must never be exported", exportedJson.contains(secretSalt))

            // 闹钟切换失败时全量事务完整回滚，不删除原有账本并清理本次新建文件
            val existingDstFish = """{"schemaVersion":1,"updatedAtMs":5,"sessions":[{"sessionId":"keep_me","dayKey":"2026-12-01","mode":"spot","startedAtMs":1,"updatedAtMs":2,"catches":3}]}"""
            val dstFishFile = File(dstLayout.legacyFishingStatsDir, "ledger.json")
            AtomicFileStore.writeTextAtomic(dstFishFile, existingDstFish)

            val failingAlarms = mockk<ScheduleAlarmManager>(relaxed = true) {
                every { rescheduleAll(any()) } throws IllegalStateException("alarm rollback test")
            }
            val importUri = mockk<Uri>()
            every { resolver.openInputStream(importUri) } returns ByteArrayInputStream(exportedJson.toByteArray(Charsets.UTF_8))
            val rollbackService = ConfigBackupService(
                context = context,
                configurationStore = InMemoryUserConfigurationStore(UserConfiguration(initialized = true)),
                scheduleStore = scheduleStore,
                alarms = failingAlarms,
                appSettings = appSettings,
                projectRepository = project,
                runnerPort = runner,
                storeReadyTimeoutMs = 50,
                storageLayoutProvider = { dstLayout },
            )
            val parsedForRollback = (rollbackService.read(importUri) as ConfigReadResult.Ready).import as ConfigImport.Restore
            assertEquals(ConfigApplyResult.Failed, rollbackService.apply(parsedForRollback))
            assertEquals(existingDstFish, dstFishFile.readText(Charsets.UTF_8))
            assertFalse("Newly restored file must be removed on rollback", dstLayout.castCalibrationFile.exists())

            // 正常全量恢复 + 反序列化 schema 校验
            every { resolver.openInputStream(importUri) } returns ByteArrayInputStream(exportedJson.toByteArray(Charsets.UTF_8))
            var refreshed = false
            val importService = ConfigBackupService(
                context = context,
                configurationStore = InMemoryUserConfigurationStore(UserConfiguration(initialized = true)),
                scheduleStore = scheduleStore,
                alarms = alarms,
                appSettings = appSettings,
                projectRepository = project,
                runnerPort = runner,
                storeReadyTimeoutMs = 50,
                storageLayoutProvider = { dstLayout },
                onFullDataRestored = { refreshed = true },
            )
            val restoreImport = (importService.read(importUri) as ConfigReadResult.Ready).import as ConfigImport.Restore
            assertEquals(ConfigApplyResult.Applied, importService.apply(restoreImport))
            assertTrue(refreshed)
            val restoredFish = FishingStatsJson.decodeFromString(FishingLedgerFile.serializer(), dstFishFile.readText(Charsets.UTF_8))
            assertEquals(7, restoredFish.sessions.single().catches)
            val restoredIsland = Json.parseToJsonElement(
                File(File(dstLayout.islandsCacheDir, "island_alpha"), "user_overrides.json").readText(Charsets.UTF_8),
            ).jsonObject
            assertEquals(3, restoredIsland["revision"]!!.jsonPrimitive.int)
            assertFalse(dstLayout.accountSaltFile.exists())

            // 拒绝路径穿越、account_salt.bin 与非合法 JSON 载荷
            try {
                FullDataBackupHelper.restoreWithRollback(
                    dstLayout,
                    FullDataBackupBundle(statsFiles = mapOf("account_stats/account_salt.bin" to """{"bad":true}""")),
                )
                fail("Should reject account_salt.bin in backup restore")
            } catch (e: IOException) {
                assertTrue(e.message!!.contains(StorageErrorCode.PATH_UNSAFE))
            }
            try {
                FullDataBackupHelper.restoreWithRollback(
                    dstLayout,
                    FullDataBackupBundle(statsFiles = mapOf("fishing_stats/ledger.json" to "{not-json")),
                )
                fail("Should reject malformed JSON payload before touching disk")
            } catch (e: IOException) {
                assertTrue(e.message!!.contains(StorageErrorCode.IO_WRITE_FAILED))
            }
            assertEquals(fishPayload, dstFishFile.readText(Charsets.UTF_8))

            // 旧格式备份（无 fullData）完全向后可读
            val legacyBackupJson = """
                {
                  "format": "maafwapp-config",
                  "formatVersion": 1,
                  "exportedAt": 42,
                  "app": { "applicationId": "com.example", "versionName": "1.0" },
                  "project": { "name": "MaaEnd", "version": "v1.0.0" },
                  "configuration": { "configurations": [] },
                  "schedules": [],
                  "appSettings": {}
                }
            """.trimIndent()
            assertEquals(null, ConfigBackupCodec.decode(legacyBackupJson).fullData)
        } finally {
            srcRoot.deleteRecursively()
            dstRoot.deleteRecursively()
        }
    }

    @Test
    fun fullBackupZip_includesDefaultAndAccountCookingBackpack_andReloadRefreshesStore() {
        val srcRoot = tempDir("backpack-backup-src-")
        val dstRoot = tempDir("backpack-backup-dst-")
        try {
            val srcLayout = StorageLayout(externalRoot = srcRoot)
            val dstLayout = StorageLayout(externalRoot = dstRoot)
            val acctKey = "acct_0123456789abcdef"

            val defaultSrcDir = File(srcLayout.accountStatsDir, "backpack_default")
            val acctSrcDir = File(File(srcLayout.accountsDir, acctKey), "backpack")
            val defaultSrcStore = CookingBackpackStore(defaultSrcDir, clock = { 1_000L })
            assertTrue(defaultSrcStore.replaceInventory(mapOf("30161" to listOf(9)), complete = true).isSuccess)
            assertTrue(
                defaultSrcStore.updateReserve(
                    ALL_FISH_RESERVE_KEY,
                    IngredientReserveRule(keep = mapOf(3 to COOKING_KEEP_ALL)),
                ).isSuccess,
            )
            assertTrue(defaultSrcStore.setCrabGuardEnabled(false).isSuccess)

            val acctSrcStore = CookingBackpackStore(acctSrcDir, clock = { 2_000L })
            assertTrue(acctSrcStore.replaceInventory(mapOf("41002" to listOf(4, 2, 1)), complete = true).isSuccess)
            assertTrue(
                acctSrcStore.upsertIngredientGroup(
                    IngredientGroup("u-fish", "Cheap", listOf(IngredientGroupItem("41002", 2))),
                ).isSuccess,
            )

            // 采集并打成便携 ZIP，再完整还原到目标存储根
            val collected = FullDataBackupHelper.collect(srcLayout)
            assertTrue("account_stats/backpack_default/cooking_backpack.json" in collected.statsFiles)
            assertTrue("account_stats/accounts/$acctKey/backpack/cooking_backpack.json" in collected.statsFiles)

            val zipBytes = FullDataBackupHelper.exportZipBytes(srcLayout)

            // 模拟目标端默认背包此前已打开（含旧内存状态）并在全量恢复后执行 reload()
            val defaultDstDir = File(dstLayout.accountStatsDir, "backpack_default")
            val liveDstStore = CookingBackpackStore(defaultDstDir, clock = { 3_000L })
            assertTrue(liveDstStore.state.value.ingredients.isEmpty())

            FullDataBackupHelper.restoreZipWithRollback(dstLayout, zipBytes)

            val reloadedDefault = liveDstStore.reload()
            assertEquals(listOf(9), reloadedDefault.ingredients["30161"])
            assertEquals(COOKING_KEEP_ALL, reloadedDefault.reserves[ALL_FISH_RESERVE_KEY]?.keepAt(3))
            assertFalse(reloadedDefault.crabGuardEnabled)

            val acctDstStore = CookingBackpackStore(File(File(dstLayout.accountsDir, acctKey), "backpack"))
            assertEquals(listOf(4, 2, 1), acctDstStore.state.value.ingredients["41002"])
            assertEquals(listOf("u-fish"), acctDstStore.state.value.ingredientGroups.map { it.id })

            // 非法账号目录名的 backpack 路径必须仍被白名单拦截
            try {
                FullDataBackupHelper.validateStatsRelPath("account_stats/accounts/invalid_acct/backpack/cooking_backpack.json")
                fail("Should reject non-whitelisted account key for cooking_backpack.json")
            } catch (e: IOException) {
                assertTrue(e.message!!.contains(StorageErrorCode.PATH_UNSAFE))
            }
        } finally {
            srcRoot.deleteRecursively()
            dstRoot.deleteRecursively()
        }
    }
}
