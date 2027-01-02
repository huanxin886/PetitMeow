package com.aliothmoon.maafw.cooking

import com.aliothmoon.maafw.ui.cooking.RECIPE_TAG_STAPLE
import com.aliothmoon.maafw.ui.cooking.RecipeCollectionFilter
import com.aliothmoon.maafw.ui.cooking.RecipeWorkbenchFilter
import com.aliothmoon.maafw.ui.cooking.buildRecipeEntries
import com.aliothmoon.maafw.ui.cooking.filterAndSortRecipes
import com.aliothmoon.maafw.ui.cooking.isStapleRecipe
import com.aliothmoon.maafw.ui.cooking.recipeTagLabelRes
import java.io.File
import java.nio.file.Files
import org.junit.Assert.assertEquals
import org.junit.Assert.assertFalse
import org.junit.Assert.assertNotNull
import org.junit.Assert.assertNull
import org.junit.Assert.assertTrue
import org.junit.Test

/**
 * 菜谱收集/解锁/熟练度与烹饪等级分账号持久化存储及主食/收集筛选单测（PR #1902）。
 */
class RecipeCollectionStoreTest {

    private fun tempDir(prefix: String): File = Files.createTempDirectory(prefix).toFile()

    @Test
    fun `toggle collected preserves unlock status and proficiency records across reload`() {
        val dir = tempDir("recipe_col_preserve")
        try {
            var now = 1_000L
            val store = RecipeCollectionStore(dir, clock = { now })

            assertTrue(store.setUnlocked("时鱼汤", true).isSuccess)
            assertTrue(store.setProficiency("时鱼汤", 3).isSuccess)
            assertTrue(store.toggleCollected("时鱼汤").isSuccess)

            var state = store.state.value
            assertTrue(state.isCollected("时鱼汤"))
            assertTrue(state.isUnlocked("时鱼汤"))
            assertEquals(3, state.proficiencyOf("时鱼汤"))

            // PR #1902：再次点击取消收集，必须完整保留解锁状态与熟练度
            now = 2_000L
            assertTrue(store.toggleCollected("时鱼汤").isSuccess)
            state = store.state.value
            assertFalse(state.isCollected("时鱼汤"))
            assertTrue(state.isUnlocked("时鱼汤"))
            assertEquals(3, state.proficiencyOf("时鱼汤"))

            // 磁盘重载后状态一致
            val reloaded = RecipeCollectionStore(dir).state.value
            assertEquals(state, reloaded)
        } finally {
            dir.deleteRecursively()
        }
    }

    @Test
    fun `cooking level and proficiency enforce valid bounds and support multi-account switchDir`() {
        val root = tempDir("recipe_col_accounts")
        val acctA = File(root, "acct_a")
        val acctB = File(root, "acct_b")
        try {
            val store = RecipeCollectionStore(acctA)
            assertNull(store.state.value.cookingLevel)

            // 合法等级写入与持久化
            assertTrue(store.setCookingLevel(12).isSuccess)
            assertEquals(12, store.state.value.cookingLevel)
            assertTrue(store.setCollectedBatch(listOf("天然沙拉", "乡野粥"), collected = true).isSuccess)

            // 非法等级与熟练度必须显式失败且不污染原状态
            assertTrue(store.setCookingLevel(0).isFailure)
            assertTrue(store.setCookingLevel(100).isFailure)
            assertTrue(store.setProficiency("天然沙拉", 5).isFailure)
            assertEquals(12, store.state.value.cookingLevel)

            // 切换到账号 B 隔离存储
            store.switchDir(acctB)
            assertNull(store.state.value.cookingLevel)
            assertTrue(store.state.value.collectedIds.isEmpty())
            assertTrue(store.setCookingLevel(5).isSuccess)
            assertTrue(store.toggleCollected("时鱼汤").isSuccess)

            // 切回账号 A 恢复原数据
            store.switchDir(acctA)
            assertEquals(12, store.state.value.cookingLevel)
            assertEquals(setOf("天然沙拉", "乡野粥"), store.state.value.collectedIds)

            // 清除烹饪等级
            assertTrue(store.setCookingLevel(null).isSuccess)
            assertNull(store.state.value.cookingLevel)
        } finally {
            root.deleteRecursively()
        }
    }

    @Test
    fun `dual corruption blocks silent overwrite until explicit clearAll`() {
        val dir = tempDir("recipe_col_corrupt")
        try {
            val primary = File(dir, RecipeCollectionStore.COLLECTION_FILE_NAME)
            val backup = File(dir, "${RecipeCollectionStore.COLLECTION_FILE_NAME}.bak")
            primary.writeText("{corrupt_primary", Charsets.UTF_8)
            backup.writeText("{corrupt_backup", Charsets.UTF_8)

            val store = RecipeCollectionStore(dir)
            assertTrue(store.isPersistBlocked)
            assertTrue(store.toggleCollected("时鱼汤").isFailure)

            // 显式清空后解除阻断并可正常写入
            assertTrue(store.clearAll().isSuccess)
            assertFalse(store.isPersistBlocked)
            assertTrue(store.toggleCollected("时鱼汤").isSuccess)
            assertTrue(store.state.value.isCollected("时鱼汤"))
        } finally {
            dir.deleteRecursively()
        }
    }

    @Test
    fun `staple tag and collection filters work accurately on sample and bundled recipes`() {
        val sample = listOf(
            CookingRecipe("乡野粥", "乡野粥", CookingCategory.SIMPLE, CookingAppliance.POT, CookingQuality.NORMAL, 40, emptyList(), tags = listOf(RECIPE_TAG_STAPLE, "素菜")),
            CookingRecipe("时鱼汤", "时鱼汤", CookingCategory.SIMPLE, CookingAppliance.POT, CookingQuality.NORMAL, 35, emptyList(), tags = listOf("荤菜", "汤羹")),
            CookingRecipe("天然沙拉", "天然沙拉", CookingCategory.SIMPLE, CookingAppliance.POT, CookingQuality.NORMAL, 30, emptyList(), tags = listOf(RECIPE_TAG_STAPLE)),
        )
        val entries = buildRecipeEntries(sample, CookingDetailsCatalog.EMPTY)
        val collected = setOf("乡野粥")

        assertTrue(isStapleRecipe(sample[0]))
        assertFalse(isStapleRecipe(sample[1]))
        assertNotNull(recipeTagLabelRes(RECIPE_TAG_STAPLE))

        val staples = filterAndSortRecipes(entries, RecipeWorkbenchFilter(stapleOnly = true), collected)
        assertEquals(listOf("乡野粥", "天然沙拉"), staples.map { it.recipe.id })

        val onlyCollected = filterAndSortRecipes(
            entries,
            RecipeWorkbenchFilter(collectionFilter = RecipeCollectionFilter.COLLECTED),
            collected,
        )
        assertEquals(listOf("乡野粥"), onlyCollected.map { it.recipe.id })

        val uncollectedStaples = filterAndSortRecipes(
            entries,
            RecipeWorkbenchFilter(stapleOnly = true, collectionFilter = RecipeCollectionFilter.UNCOLLECTED),
            collected,
        )
        assertEquals(listOf("天然沙拉"), uncollectedStaples.map { it.recipe.id })
    }

    @Test
    fun `PR 1902 undo handle is cross-account safe preserves unlock proficiency and blocks drifted overwrite`() {
        val root = tempDir("recipe_col_undo_cross_acct")
        val acctA = File(root, "acct_a")
        val acctB = File(root, "acct_b")
        try {
            val store = RecipeCollectionStore(acctA)
            assertTrue(store.setUnlocked("时鱼汤", true).isSuccess)
            assertTrue(store.setProficiency("时鱼汤", 4).isSuccess)
            assertTrue(store.setCookingLevel(9).isSuccess)

            // 账号 A 点图标切换收集态并拿到撤销句柄
            val toggleRes = store.toggleCollectedWithUndo("时鱼汤").getOrThrow()
            val handleA = toggleRes.undoHandle
            assertNotNull(handleA)
            assertTrue(store.state.value.isCollected("时鱼汤"))

            // 切换到账号 B：使用账号 A 的句柄撤销必须被拒绝，且绝不污染账号 B！
            store.switchDir(acctB)
            assertTrue(store.setCollected("时鱼汤", true).isSuccess)
            val crossUndo = store.undoCollected(handleA!!).getOrThrow()
            assertFalse("Cross-account undo must be rejected", crossUndo)
            assertTrue("Account B must remain untouched", store.state.value.isCollected("时鱼汤"))

            // 切回账号 A：状态未漂移，原位撤销成功且完整保留解锁/熟练度/烹饪等级
            store.switchDir(acctA)
            val okUndo = store.undoCollected(handleA).getOrThrow()
            assertTrue(okUndo)
            assertFalse(store.state.value.isCollected("时鱼汤"))
            assertTrue(store.state.value.isUnlocked("时鱼汤"))
            assertEquals(4, store.state.value.proficiencyOf("时鱼汤"))
            assertEquals(9, store.state.value.cookingLevel)

            // 批量切换并验证漂移保护：期间手动改写其中一项后，旧批量句柄拒绝覆盖
            assertTrue(store.setCollected("乡野粥", true).isSuccess)
            val batchRes = store.setCollectedBatchWithUndo(listOf("乡野粥", "天然沙拉"), collected = true).getOrThrow()
            val batchHandle = batchRes.undoHandle!!
            assertEquals(setOf("天然沙拉"), batchHandle.affectedIds)
            // 手动把天然沙拉改回未收集 -> 旧批量句柄检测到漂移拒绝回写
            assertTrue(store.setCollected("天然沙拉", false).isSuccess)
            assertFalse(store.undoCollected(batchHandle).getOrThrow())
            assertFalse(store.state.value.isCollected("天然沙拉"))
            assertTrue(store.state.value.isCollected("乡野粥"))
        } finally {
            root.deleteRecursively()
        }
    }
}
