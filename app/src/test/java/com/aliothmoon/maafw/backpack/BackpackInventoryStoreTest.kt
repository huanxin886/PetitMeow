package com.aliothmoon.maafw.backpack

import com.aliothmoon.maafw.config.backup.FullDataBackupHelper
import com.aliothmoon.maafw.crafting.CraftMaterialCatalog
import com.aliothmoon.maafw.crafting.CraftQueueRuntimeStore
import com.aliothmoon.maafw.runner.BackpackSyncBus
import io.github.huanxin886.petitmeow.core.storage.StorageLayout
import java.io.File
import org.junit.After
import org.junit.Assert.assertEquals
import org.junit.Assert.assertFalse
import org.junit.Assert.assertNotNull
import org.junit.Assert.assertNull
import org.junit.Assert.assertTrue
import org.junit.Rule
import org.junit.Test
import org.junit.rules.TemporaryFolder

/**
 * 六页签背包库存持久化与语义单元测试（对齐上游 PR #1606 / #1617 / #1635）：
 * 覆盖 `BagSectionId` 映射、`carried` 沿用与最早时间戳保持、整页清空、`manual` 与 `edited` 零库存区分、
 * `switchDir` 账号隔离与 `.bak` 恢复 / 双损坏 fail-closed 写保护。
 */
class BackpackInventoryStoreTest {

    @get:Rule
    val tempFolder = TemporaryFolder()

    @After
    fun tearDown() {
        BackpackSyncBus.resetForTest()
    }

    private fun minimalCatalog(): CraftMaterialCatalog = CraftMaterialCatalog.fromJson(
        """{"materials":{"30104":"碎木","30136":"陨星矿石","30031":"树胶","30108":"原木"},"items":[]}""",
    )

    @Test
    fun `bag section enum maps all 6 tabs including Clothes and Other`() {
        assertEquals(6, BagSectionId.entries.size)
        assertEquals("Consumables", BagSectionId.CONSUMABLES.cppTabName)
        assertEquals("Planting", BagSectionId.PLANTING.cppTabName)
        assertEquals("Creatures", BagSectionId.CREATURES.cppTabName)
        assertEquals("Clothes", BagSectionId.CLOTHING.cppTabName)
        assertEquals("Furniture", BagSectionId.FURNITURE.cppTabName)
        assertEquals("Other", BagSectionId.OTHERS.cppTabName)

        assertEquals(BagSectionId.CLOTHING, BagSectionId.fromKey("clothing"))
        assertEquals(BagSectionId.CLOTHING, BagSectionId.fromCppTabName("Clothes"))
        assertEquals(BagSectionId.CLOTHING, BagSectionId.parse("CLOTHES"))
        assertEquals(BagSectionId.OTHERS, BagSectionId.fromKey("others"))
        assertEquals(BagSectionId.OTHERS, BagSectionId.fromCppTabName("Other"))
        assertEquals(BagSectionId.OTHERS, BagSectionId.parse("other"))
        assertNull(BagSectionId.parse("ingredients"))
        assertNull(BagSectionId.parse(""))
    }

    @Test
    fun `carried retains missing items when unknown gt 0 or not whole preserving earliest carriedAtMs and clears on clean whole scan`() {
        val dir = tempFolder.newFolder("acct_carried")
        var now = 1_000L
        val store = BackpackInventoryStore(dir, clock = { now })

        // 首次有未识别格子扫描：尚无历史记录，不产生 carried
        assertTrue(
            store.applyScanResult(
                section = BagSectionId.FURNITURE,
                items = mapOf("1" to 5, "2" to 3, "3" to null),
                unknown = 1,
                whole = false,
                nowMs = now,
            ).isSuccess,
        )
        val first = store.state.value[BagSectionId.FURNITURE]!!
        assertTrue(first.carried.isEmpty())
        assertNull(first.carriedAtMs)
        assertFalse(first.isCleanScan)

        // 第二次扫描（unknown = 2）：2 与 3 未见到 -> 转入 carried，carriedAtMs 记为首次扫描时间 1000
        now = 2_000L
        assertTrue(
            store.applyScanResult(
                section = BagSectionId.FURNITURE,
                items = mapOf("1" to 4),
                unknown = 2,
                whole = false,
                nowMs = now,
            ).isSuccess,
        )
        val second = store.state.value[BagSectionId.FURNITURE]!!
        assertEquals(mapOf("1" to 4), second.items)
        assertEquals(mapOf("2" to 3, "3" to null), second.carried)
        assertEquals(1_000L, second.carriedAtMs)

        // 第三次扫描（unknown = 0 但 whole = false）：2 再次出现离开 carried，1 转入 carried，3 保留且最早时间仍为 1000
        now = 3_000L
        assertTrue(
            store.applyScanResult(
                section = BagSectionId.FURNITURE,
                items = mapOf("2" to 1),
                unknown = 0,
                whole = false,
                nowMs = now,
            ).isSuccess,
        )
        val third = store.state.value[BagSectionId.FURNITURE]!!
        assertEquals(mapOf("2" to 1), third.items)
        assertEquals(mapOf("1" to 4, "3" to null), third.carried)
        assertEquals(1_000L, third.carriedAtMs)
        assertFalse(third.isCleanScan)

        // 先手动改一项产生 edited，再执行完整无误扫描（unknown == 0 && whole == true）-> carried 与 edited 全部清空
        now = 3_500L
        assertTrue(store.editSingleItem(BagSectionId.FURNITURE, "9", 2, nowMs = now).isSuccess)
        assertTrue("9" in store.state.value[BagSectionId.FURNITURE]!!.edited)

        now = 4_000L
        assertTrue(
            store.applyScanResult(
                section = BagSectionId.FURNITURE,
                items = mapOf("2" to 1),
                unknown = 0,
                whole = true,
                nowMs = now,
            ).isSuccess,
        )
        val clean = store.state.value[BagSectionId.FURNITURE]!!
        assertEquals(mapOf("2" to 1), clean.items)
        assertTrue(clean.carried.isEmpty())
        assertNull(clean.carriedAtMs)
        assertTrue(clean.edited.isEmpty())
        assertTrue(clean.isCleanScan)
    }

    @Test
    fun `editSingleItem zero or null proves HeldCount 0 0 while manual unmentioned stays unbounded`() {
        val dir = tempFolder.newFolder("acct_manual")
        val store = BackpackInventoryStore(dir, clock = { 5_000L })
        val catalog = minimalCatalog()

        // 在从未扫描过的 planting 页签上手动编辑：页签标记为 manual
        assertTrue(store.editSingleItem(BagSectionId.PLANTING, "30104", 7, nowMs = 5_000L).isSuccess)
        assertTrue(store.editSingleItem(BagSectionId.PLANTING, "30031", 0, nowMs = 5_100L).isSuccess)
        assertTrue(store.editSingleItem(BagSectionId.PLANTING, "30108", null, nowMs = 5_200L).isSuccess)

        val section = store.state.value[BagSectionId.PLANTING]!!
        assertEquals(BagSectionState.SOURCE_MANUAL, section.source)
        assertTrue(section.isManual)
        assertFalse(section.isCleanScan)
        assertEquals(mapOf("30104" to 7), section.items)
        assertEquals(setOf("30104", "30031", "30108"), section.edited.keys)

        val shelves = store.bagShelves()
        // 手动填入 7 -> 确认 (7, 7)
        assertEquals(HeldCount(7, 7), catalog.heldCount(shelves, "30104"))
        // 手动清零（0 或 null）-> 确认 (0, 0)，绝非 Infinity
        assertEquals(HeldCount(0, 0), catalog.heldCount(shelves, "30031"))
        assertEquals(HeldCount(0, 0), catalog.heldCount(shelves, "30108"))
        assertEquals(0, catalog.heldCount(shelves, "30031").certainCount)
        // manual 页签上未提及的陨星矿石（30136）-> (0, MAX_VALUE)，绝不能误当成 0
        val unmentioned = catalog.heldCount(shelves, "30136")
        assertEquals(HeldCount(0, HeldCount.UNBOUNDED), unmentioned)
        assertTrue(unmentioned.isUnbounded)
        assertNull(unmentioned.certainCount)

        // 随后执行一次有未识别格子的扫描：手录项 30104 会被沿用到 carried，source 切换为 scan
        assertTrue(
            store.applyScanResult(
                section = BagSectionId.PLANTING,
                items = mapOf("30136" to 2),
                unknown = 1,
                whole = false,
                nowMs = 6_000L,
            ).isSuccess,
        )
        val afterScan = store.state.value[BagSectionId.PLANTING]!!
        assertEquals(BagSectionState.SOURCE_SCAN, afterScan.source)
        assertEquals(mapOf("30104" to 7), afterScan.carried)
        // 沿用旧数不可当成确定库存
        assertEquals(HeldCount(0, HeldCount.UNBOUNDED), catalog.heldCount(store.bagShelves(), "30104"))
        assertEquals(HeldCount(2, 2), catalog.heldCount(store.bagShelves(), "30136"))
    }

    @Test
    fun `editSingleItem on scanned section preserves scan timestamp and removes item from carried`() {
        val dir = tempFolder.newFolder("acct_edit_scanned")
        val store = BackpackInventoryStore(dir, clock = { 1_000L })

        assertTrue(
            store.applyScanResult(
                section = BagSectionId.PLANTING,
                items = mapOf("30104" to 5, "30136" to 6),
                unknown = 1,
                whole = false,
                nowMs = 1_000L,
            ).isSuccess,
        )
        assertTrue(
            store.applyScanResult(
                section = BagSectionId.PLANTING,
                items = mapOf("30104" to 5),
                unknown = 1,
                whole = false,
                nowMs = 2_000L,
            ).isSuccess,
        )
        assertEquals(mapOf("30136" to 6), store.state.value[BagSectionId.PLANTING]!!.carried)

        // 手动修改 carried 中的 30136 为 8：清空 carried 且保留原扫描时间 2000 与 unknown=1
        assertTrue(store.editSingleItem(BagSectionId.PLANTING, "30136", 8, nowMs = 3_000L).isSuccess)
        val section = store.state.value[BagSectionId.PLANTING]!!
        assertEquals(2_000L, section.updatedAtMs)
        assertEquals(1, section.unknown)
        assertEquals(BagSectionState.SOURCE_SCAN, section.source)
        assertEquals(mapOf("30104" to 5, "30136" to 8), section.items)
        assertTrue(section.carried.isEmpty())
        assertNull(section.carriedAtMs)
        assertEquals(3_000L, section.edited["30136"])
    }

    @Test
    fun `switchDir isolates accounts and recovers automatically from backup on primary corruption`() {
        val acctA = tempFolder.newFolder("acct_a")
        val acctB = tempFolder.newFolder("acct_b")
        val store = BackpackInventoryStore(acctA, clock = { 10_000L })

        // 账号 A 连续两次落盘，确保主文件与 .bak 均存在合法镜像
        assertTrue(
            store.applyScanResult(
                section = BagSectionId.PLANTING,
                items = mapOf("30104" to 12, "30128" to null),
                unknown = 0,
                whole = true,
                nowMs = 10_000L,
            ).isSuccess,
        )
        assertTrue(
            store.applyScanResult(
                section = BagSectionId.CLOTHING,
                items = mapOf("7" to 1),
                unknown = 0,
                whole = true,
                nowMs = 10_500L,
            ).isSuccess,
        )

        // 切换至账号 B：独立空状态，写入独立数据
        val stateB = store.switchDir(acctB)
        assertTrue(stateB.sections.isEmpty())
        assertTrue(
            store.applyScanResult(
                section = BagSectionId.CREATURES,
                items = mapOf("44053" to 3),
                unknown = 0,
                whole = true,
                nowMs = 11_000L,
            ).isSuccess,
        )

        // 切回账号 A：完整恢复且含 null 件数条目
        val restoredA = store.switchDir(acctA)
        assertEquals(mapOf("30104" to 12, "30128" to null), restoredA[BagSectionId.PLANTING]?.items)
        assertEquals(mapOf("7" to 1), restoredA[BagSectionId.CLOTHING]?.items)
        assertNull(restoredA[BagSectionId.CREATURES])

        // 模拟账号 A 主文件损坏而 .bak 完好：重载应自动从 .bak 恢复且不阻塞后续写盘
        val primary = File(acctA, BackpackInventoryStore.BACKPACK_INVENTORY_FILE_NAME)
        val backup = File(acctA, "${BackpackInventoryStore.BACKPACK_INVENTORY_FILE_NAME}.bak")
        assertTrue("backup file must exist after second save", backup.isFile)
        primary.writeText("{corrupted_primary_json", Charsets.UTF_8)

        val recoveredStore = BackpackInventoryStore(acctA, clock = { 12_000L })
        assertFalse(recoveredStore.isPersistBlocked)
        assertEquals(mapOf("30104" to 12, "30128" to null), recoveredStore.state.value[BagSectionId.PLANTING]?.items)
        assertTrue(recoveredStore.editSingleItem(BagSectionId.OTHERS, "29013", 2, nowMs = 12_500L).isSuccess)

        // 模拟主备双损坏：进入 fail-closed 写保护，拒绝静默覆盖直至 clearAll
        val dualDir = tempFolder.newFolder("acct_dual_corrupt")
        File(dualDir, BackpackInventoryStore.BACKPACK_INVENTORY_FILE_NAME).writeText("{bad", Charsets.UTF_8)
        File(dualDir, "${BackpackInventoryStore.BACKPACK_INVENTORY_FILE_NAME}.bak").writeText("{bad_bak", Charsets.UTF_8)
        val blockedStore = BackpackInventoryStore(dualDir)
        assertTrue(blockedStore.isPersistBlocked)
        assertNotNull(blockedStore.lastStorageError.value)
        assertTrue(blockedStore.editSingleItem(BagSectionId.PLANTING, "30104", 1).isFailure)

        assertTrue(blockedStore.clearAll().isSuccess)
        assertFalse(blockedStore.isPersistBlocked)
        assertTrue(blockedStore.editSingleItem(BagSectionId.PLANTING, "30104", 1).isSuccess)
    }

    @Test
    fun `BackpackSyncBus counts dropped id zero items as unknown and forces whole false preserving carried`() {
        val dir = tempFolder.newFolder("acct_drop_id_zero")
        var now = 20_000L
        val store = BackpackInventoryStore(dir, clock = { now })

        // 预先写入历史库存：30104=5, 30136=8
        assertTrue(
            store.applyScanResult(
                section = BagSectionId.PLANTING,
                items = mapOf("30104" to 5, "30136" to 8),
                unknown = 0,
                whole = true,
                nowMs = now,
            ).isSuccess,
        )

        BackpackSyncBus.initialize(
            backpackStoreProvider = { store },
            activeAccountKeyProvider = { "acct_0123456789abcdef" },
        )

        // 数组形态包含未收录 id=0 条目（即便载荷宣称 unknown=0, whole=true），也必须计入 unknown 并强制 whole=false 保护 carried
        now = 21_000L
        val arrayPayload = """
            {
              "phase": "backpack_scan_sync",
              "account_key": "",
              "tab": "planting",
              "unknown": 0,
              "whole": true,
              "items": [
                { "id": 30104, "name": "碎木", "count": 5 },
                { "id": 0, "name": "未收录新品", "count": 2 }
              ]
            }
        """.trimIndent()
        assertTrue(BackpackSyncBus.onBackpackScanSync(arrayPayload))

        val afterArray = store.state.value[BagSectionId.PLANTING]!!
        assertEquals(mapOf("30104" to 5), afterArray.items)
        assertEquals(1, afterArray.unknown)
        assertFalse(afterArray.whole)
        assertFalse(afterArray.isCleanScan)
        assertEquals(mapOf("30136" to 8), afterArray.carried)

        // 对象形态包含 "0" 与非法负数计数同样累加入 droppedCount 并禁止 whole=true
        now = 22_000L
        val objectPayload = """
            {
              "phase": "backpack_scan_sync",
              "account_key": "acct_0123456789abcdef",
              "section": "planting",
              "unknown": 0,
              "whole": true,
              "items": {
                "30104": 5,
                "0": 3,
                "30031": -2
              }
            }
        """.trimIndent()
        assertTrue(BackpackSyncBus.onBackpackScanSync(objectPayload))

        val afterObject = store.state.value[BagSectionId.PLANTING]!!
        assertEquals(mapOf("30104" to 5), afterObject.items)
        assertEquals(2, afterObject.unknown)
        assertFalse(afterObject.whole)
        assertEquals(mapOf("30136" to 8), afterObject.carried)
    }

    @Test
    fun `FullDataBackupHelper collects and restores backpack_inventory and craft_queue_runtime for default and scoped accounts`() {
        val srcRoot = tempFolder.newFolder("backup_src")
        val dstRoot = tempFolder.newFolder("backup_dst")
        val acctKey = "acct_0123456789abcdef"

        val defaultBackpackRel = "account_stats/backpack_default/${BackpackInventoryStore.BACKPACK_INVENTORY_FILE_NAME}"
        val defaultCraftRel = "account_stats/backpack_default/${CraftQueueRuntimeStore.CRAFT_QUEUE_RUNTIME_FILE_NAME}"
        val scopedBackpackRel = "account_stats/accounts/$acctKey/backpack/${BackpackInventoryStore.BACKPACK_INVENTORY_FILE_NAME}"
        val scopedCraftRel = "account_stats/accounts/$acctKey/backpack/${CraftQueueRuntimeStore.CRAFT_QUEUE_RUNTIME_FILE_NAME}"

        val sampleBackpackJson = """{"schemaVersion":1,"sections":{},"updatedAtMs":1000}"""
        val sampleCraftJson = """{"schemaVersion":1,"entries":[],"made":{},"updatedAtMs":2000}"""

        listOf(
            defaultBackpackRel to sampleBackpackJson,
            defaultCraftRel to sampleCraftJson,
            scopedBackpackRel to sampleBackpackJson,
            scopedCraftRel to sampleCraftJson,
        ).forEach { (rel, content) ->
            val target = File(srcRoot, rel)
            target.parentFile?.mkdirs()
            target.writeText(content, Charsets.UTF_8)
        }

        val collected = FullDataBackupHelper.collect(StorageLayout(externalRoot = srcRoot))
        assertEquals(sampleBackpackJson, collected.statsFiles[defaultBackpackRel])
        assertEquals(sampleCraftJson, collected.statsFiles[defaultCraftRel])
        assertEquals(sampleBackpackJson, collected.statsFiles[scopedBackpackRel])
        assertEquals(sampleCraftJson, collected.statsFiles[scopedCraftRel])

        FullDataBackupHelper.restoreWithRollback(StorageLayout(externalRoot = dstRoot), collected)
        assertEquals(sampleBackpackJson, File(dstRoot, defaultBackpackRel).readText(Charsets.UTF_8))
        assertEquals(sampleCraftJson, File(dstRoot, defaultCraftRel).readText(Charsets.UTF_8))
        assertEquals(sampleBackpackJson, File(dstRoot, scopedBackpackRel).readText(Charsets.UTF_8))
        assertEquals(sampleCraftJson, File(dstRoot, scopedCraftRel).readText(Charsets.UTF_8))
    }
}
