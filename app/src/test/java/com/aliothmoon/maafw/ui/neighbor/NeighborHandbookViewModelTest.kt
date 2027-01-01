package com.aliothmoon.maafw.ui.neighbor

import com.aliothmoon.maafw.TestSources
import com.aliothmoon.maafw.neighbor.CLOTHING_ASSET_PATH
import com.aliothmoon.maafw.neighbor.FURNITURE_ASSET_PATH
import com.aliothmoon.maafw.neighbor.GiftReaction
import com.aliothmoon.maafw.neighbor.GiftSupply
import com.aliothmoon.maafw.neighbor.GiftUnlockHint
import com.aliothmoon.maafw.neighbor.HeldGift
import com.aliothmoon.maafw.neighbor.NEIGHBORS_ASSET_PATH
import com.aliothmoon.maafw.neighbor.NEIGHBOR_GIFT_TAGS_ASSET_PATH
import com.aliothmoon.maafw.neighbor.NeighborGiftCatalog
import com.aliothmoon.maafw.neighbor.NeighborPreferenceStore
import com.aliothmoon.maafw.neighbor.ObservedCredit
import com.aliothmoon.maafw.neighbor.ObservedCreditOutcome
import com.aliothmoon.maafw.neighbor.PlanObjective
import com.aliothmoon.maafw.neighbor.giftKey
import java.io.File
import java.nio.file.Files
import org.junit.Assert.assertEquals
import org.junit.Assert.assertFalse
import org.junit.Assert.assertNotNull
import org.junit.Assert.assertNull
import org.junit.Assert.assertTrue
import org.junit.Test

class NeighborHandbookViewModelTest {

    private fun assetFile(relativePath: String): File =
        TestSources.resolve("src/main/assets/$relativePath")

    private fun loadRealCatalog(): NeighborGiftCatalog {
        val flowerColors = NeighborGiftCatalog.parseFlowerColors(
            assetFile("data/flower_details.json").readText(Charsets.UTF_8),
        )
        return NeighborGiftCatalog.fromFiles(
            neighborsFile = assetFile(NEIGHBORS_ASSET_PATH),
            giftTagsFile = assetFile(NEIGHBOR_GIFT_TAGS_ASSET_PATH),
            furnitureFile = assetFile(FURNITURE_ASSET_PATH),
            clothingFile = assetFile(CLOTHING_ASSET_PATH),
            flowerColorsByName = flowerColors,
        )
    }

    private fun withTempDir(block: (File) -> Unit) {
        val dir = Files.createTempDirectory("neighbor-handbook-vm-test").toFile()
        try {
            block(dir)
        } finally {
            dir.deleteRecursively()
        }
    }

    @Test
    fun avatarToggleCancelsAutoMetPreservesRecordsAndSupportsCrossAccountUndo() {
        withTempDir { dir ->
            val catalog = loadRealCatalog()
            val prefStore = NeighborPreferenceStore(File(dir, "prefs"))
            val dirStore = NeighborDirectoryStore(File(dir, "dir"))
            val vm = NeighborHandbookViewModel(
                preferenceStore = prefStore,
                directoryStore = dirStore,
                dayKeyProvider = { "2026-12-31" },
            )

            vm.setCatalog(catalog, accountId = "acct_aaaaaaaaaaaaaaaa")
            assertEquals(10, vm.uiState.value.totalNeighborsCount)
            assertEquals(0, vm.uiState.value.metCount)

            // 标记鹤玉入住并解锁一条喜好 -> 自动进入已结识态且出现在礼物推荐
            vm.setSettled("heyu", true)
            val whiteTag = catalog.neighbor("heyu")!!.gifts.like.first { it.name == "白色" }
            vm.markPreferenceFound("heyu", GiftReaction.LIKE, giftKey(whiteTag), whiteTag.name)
            assertTrue("heyu" in vm.uiState.value.effectiveMetIds)
            assertEquals(1, vm.uiState.value.waitingRows.size)

            // #1902：点头像直接取消结识，隐藏于每日礼物推荐，但完整保留入住标记与已解锁喜好
            vm.toggleMet("heyu")
            assertFalse("heyu" in vm.uiState.value.effectiveMetIds)
            assertTrue(vm.uiState.value.waitingRows.isEmpty())
            assertTrue(dirStore.load("acct_aaaaaaaaaaaaaaaa").isSettled("heyu"))
            assertTrue(prefStore.isPreferenceFound("acct_aaaaaaaaaaaaaaaa", "heyu", GiftReaction.LIKE, "#白色"))

            // 切换账号 B 后撤销，仅恢复账号 A 中鹤玉的结识态，绝不污染账号 B
            vm.syncContext(accountId = "acct_bbbbbbbbbbbbbbbb", languageTag = "zh-CN")
            assertEquals(0, vm.uiState.value.metCount)
            vm.performUndo()
            assertEquals(0, vm.uiState.value.metCount)

            vm.syncContext(accountId = "acct_aaaaaaaaaaaaaaaa", languageTag = "zh-CN")
            assertTrue("heyu" in vm.uiState.value.effectiveMetIds)
            assertEquals(1, vm.uiState.value.waitingRows.size)
        }
    }

    @Test
    fun observedDoubleTagCreditGuidesHeyuGiftPlanAndPreferenceHintsWithoutAutoUnlock() {
        val catalog = loadRealCatalog()
        val prefStore = NeighborPreferenceStore(storageDir = null)
        val dirStore = NeighborDirectoryStore(rootDir = null)
        val account = "default"
        val heyu = catalog.neighbor("heyu")!!

        // 模拟 PR #1904 场景：鹤玉仅「浴缸」未解锁，其余 9 条喜好已解锁
        for (reaction in GiftReaction.entries) {
            for (gift in heyu.gifts.entriesFor(reaction)) {
                val unlocked = !(reaction == GiftReaction.LIKE && gift.name == "浴缸")
                prefStore.setPreference(account, "heyu", reaction, giftKey(gift), unlocked)
            }
        }
        dirStore.setSettled(account, "heyu", true)

        val customSupply = GiftSupply(
            ids = mapOf("蓝色拼花瓷浴缸" to "1001", "不知寒梅浴桶" to "1002"),
            bag = mapOf(
                "蓝色拼花瓷浴缸" to HeldGift(id = "1001", count = 2, value = 96.0),
                "不知寒梅浴桶" to HeldGift(id = "1002", count = 2, value = 114.0),
            ),
            purchases = 5,
        )

        val vm = NeighborHandbookViewModel(
            preferenceStore = prefStore,
            directoryStore = dirStore,
            dayKeyProvider = { "2026-12-31" },
            supplyOverride = { customSupply },
        )
        vm.setCatalog(catalog, accountId = account)
        vm.setPlanObjective(PlanObjective.COST)

        // 1. 礼物推荐选择实测计入「浴缸」的不知寒梅浴桶（114 碎钱），而非更便宜但实测计入「白色」的蓝色拼花瓷浴缸（96 碎钱）
        val row = vm.uiState.value.waitingRows.single()
        assertNotNull(row.choice)
        assertEquals("不知寒梅浴桶", row.choice!!.name)
        assertEquals(ObservedCredit(credited = "浴缸", other = "白色"), row.observedCredit)
        assertTrue(row.choice!!.fresh)
        assertTrue("observed overlap must remain doubtful until confirmed", row.choice!!.doubtful)
        assertEquals(0, vm.uiState.value.freshChoiceCount)

        // 2. 展开「浴缸」偏好详情：不知寒梅浴桶排前且标为 HIT，蓝色拼花瓷浴缸标为 MISS
        val tubGift = heyu.gifts.like.first { it.name == "浴缸" }
        vm.openPreferenceSheet("heyu", GiftReaction.LIKE, tubGift)
        val sheet = vm.uiState.value.inspectedPreference!!
        val bucketItem = sheet.orderedItems.first { it.name == "不知寒梅浴桶" }
        val porcelainItem = sheet.orderedItems.first { it.name == "蓝色拼花瓷浴缸" }
        assertEquals(0, bucketItem.unlockRank)
        assertEquals(
            GiftUnlockHint.Possible(by = "白色", observed = ObservedCreditOutcome.HIT),
            bucketItem.hint,
        )
        assertEquals(2, porcelainItem.unlockRank)
        assertEquals(
            GiftUnlockHint.Possible(by = "白色", observed = ObservedCreditOutcome.MISS),
            porcelainItem.hint,
        )

        // 3. 送出后记录当日已送，但绝不自动将「浴缸」标为已解锁；支持撤销与跳过重排
        vm.markGiftSent("heyu", row.choice)
        assertTrue(vm.uiState.value.waitingRows.isEmpty())
        assertEquals(1, vm.uiState.value.sentRows.size)
        assertEquals("不知寒梅浴桶", vm.uiState.value.sentRows.single().sentGiftName)
        assertFalse(prefStore.isPreferenceFound(account, "heyu", GiftReaction.LIKE, "#浴缸"))

        vm.undoGiftSent("heyu")
        assertEquals(1, vm.uiState.value.waitingRows.size)

        vm.skipGiftToday("heyu", "不知寒梅浴桶")
        val afterSkip = vm.uiState.value.waitingRows.single().choice
        assertNotNull(afterSkip)
        assertEquals("蓝色拼花瓷浴缸", afterSkip!!.name)
    }

    @Test
    fun wardrobeFiltersBodySizesAndDislikeTestsWorkEndToEnd() {
        val catalog = loadRealCatalog()
        val prefStore = NeighborPreferenceStore(storageDir = null)
        val dirStore = NeighborDirectoryStore(rootDir = null)
        val account = "default"

        // 标记蛮蛮入住且「辣椒」未解锁，背包中有辣椒可触发反感试探
        dirStore.setSettled(account, "manna", true)
        prefStore.setPreference(account, "manna", GiftReaction.DISLIKE, "#辣椒", false)

        val vm = NeighborHandbookViewModel(
            preferenceStore = prefStore,
            directoryStore = dirStore,
            dayKeyProvider = { "2026-12-31" },
            supplyOverride = { base ->
                base.copy(
                    bag = base.bag + ("辣椒" to HeldGift(id = "50099", count = 3, value = 10.0)),
                )
            },
        )
        vm.setCatalog(catalog, accountId = account)

        // 反感试探命中「辣椒」，标记已试探后解锁并消失
        val mannaRow = vm.uiState.value.waitingRows.single { it.neighbor.id == "manna" }
        assertEquals(1, mannaRow.dislikeTests.size)
        assertEquals("辣椒", mannaRow.dislikeTests.single().item)
        vm.markPreferenceFound("manna", GiftReaction.DISLIKE, "#辣椒", "辣椒")
        assertTrue(vm.uiState.value.waitingRows.single { it.neighbor.id == "manna" }.dislikeTests.isEmpty())

        // 大体型多杰朗衣橱过滤掉所有下装（bottoms）与鞋子（footwear），中等体型蛮蛮则包含
        vm.inspectNeighbor("dorjelang")
        val dorjelangWardrobe = vm.uiState.value.inspectedWardrobe
        assertTrue(dorjelangWardrobe.isNotEmpty())
        assertTrue(dorjelangWardrobe.none { it.item.kind == "bottoms" || it.item.kind == "footwear" })

        vm.inspectNeighbor("manna")
        val mannaWardrobe = vm.uiState.value.inspectedWardrobe
        assertTrue(mannaWardrobe.any { it.item.kind == "bottoms" })
        assertTrue(mannaWardrobe.any { it.item.kind == "footwear" })

        // 切换普通款服饰拥有状态
        val firstClothingId = mannaWardrobe.first().item.id
        assertFalse(vm.uiState.value.inspectedWardrobe.first { it.item.id == firstClothingId }.owned)
        vm.toggleOwnedClothing(firstClothingId)
        assertTrue(vm.uiState.value.inspectedWardrobe.first { it.item.id == firstClothingId }.owned)
        assertNull(vm.uiState.value.storageErrorMessage)
    }
}
