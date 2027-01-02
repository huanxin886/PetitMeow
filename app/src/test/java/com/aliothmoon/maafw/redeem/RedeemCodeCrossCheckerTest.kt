package com.aliothmoon.maafw.redeem

import java.io.File
import java.time.LocalDateTime
import java.time.ZoneOffset
import okhttp3.OkHttpClient
import org.junit.Assert.assertEquals
import org.junit.Assert.assertFalse
import org.junit.Assert.assertTrue
import org.junit.Rule
import org.junit.Test
import org.junit.rules.TemporaryFolder

class RedeemCodeCrossCheckerTest {

    @get:Rule
    val tempFolder = TemporaryFolder()

    private fun utc8Millis(year: Int, month: Int, day: Int, hour: Int = 0, minute: Int = 0): Long =
        LocalDateTime.of(year, month, day, hour, minute, 0)
            .toInstant(ZoneOffset.ofHours(8))
            .toEpochMilli()

    @Test
    fun `parseCustomInputTokens splits ascii and fullwidth separators cleanly`() {
        val raw = "  CODE1,CODE2;CODE3\nCODE4\tCODE5\uFF0CCODE6\uFF1BCODE7\u3001CODE8|CODE9  "
        val parsed = RedeemCodeCrossChecker.parseCustomInputTokens(raw)
        assertEquals(
            listOf("CODE1", "CODE2", "CODE3", "CODE4", "CODE5", "CODE6", "CODE7", "CODE8", "CODE9"),
            parsed,
        )
        assertTrue(RedeemCodeCrossChecker.parseCustomInputTokens("   \n\t , ; ").isEmpty())
    }

    @Test
    fun `crossCheckCustomInput labels all statuses accurately and isolates by account hash`() {
        val nowMs = utc8Millis(2026, 12, 20, 12, 0)
        val acctA = requireNotNull(RedeemCodeSyncRepository.hashAccountUid("111222333"))
        val acctB = requireNotNull(RedeemCodeSyncRepository.hashAccountUid("444555666"))

        val catalog = RedeemCatalogSnapshot(
            author = "Tester",
            source = RedeemCatalogSource.CACHE,
            codes = listOf(
                RedeemCodeEntry(code = "ONLINE01", reward = "Coins", expiresAt = "2027-01-10 10:00"),
                RedeemCodeEntry(code = "EXPIRED01", reward = "Old", expiresAt = "2026-12-01 00:00"),
            ),
        )
        val snapshot = RedeemSyncUiSnapshot(
            catalog = catalog,
            activeAccountHash = acctA,
            knownAccountHashes = listOf(RedeemCodeSyncRepository.DEFAULT_ACCOUNT_HASH, acctA, acctB),
            recordsByAccount = mapOf(
                acctA to mapOf(
                    "USED_A" to RedeemCodeRecord(RedeemCodeRecord.OUTCOME_REDEEMED, 1000L),
                    "BAD_A" to RedeemCodeRecord(RedeemCodeRecord.OUTCOME_INVALID, 2000L),
                ),
                acctB to mapOf(
                    "USED_B" to RedeemCodeRecord(RedeemCodeRecord.OUTCOME_REDEEMED, 3000L),
                ),
            ),
            nowEpochMs = nowMs,
        )

        val input = "BrandNew1, used_a, BAD_A, online01, EXPIRED01, brandnew1, xx, INV@LID, NewTwo_2"
        val resA = RedeemCodeCrossChecker.crossCheckCustomInput(input, snapshot, acctA, nowMs)

        assertEquals(9, resA.totalParsedCount)
        assertEquals(listOf("BrandNew1", "NewTwo_2"), resA.newCustomCodes)
        assertEquals(1, resA.alreadyRedeemedCount)
        assertEquals(1, resA.alreadyInvalidCount)
        assertEquals(2, resA.accountMatchedCount)
        assertEquals(1, resA.inOnlineCatalogCount)
        assertEquals(1, resA.inCatalogExpiredCount)
        assertEquals(1, resA.duplicateInInputCount)
        assertEquals(2, resA.invalidFormatCount)
        assertEquals(7, resA.filteredOutCount)

        val statusByToken = resA.items.associate { it.rawToken to it.status }
        assertEquals(CustomCodeCrossStatus.NEW_READY, statusByToken["BrandNew1"])
        assertEquals(CustomCodeCrossStatus.ALREADY_REDEEMED, statusByToken["used_a"])
        assertEquals(CustomCodeCrossStatus.ALREADY_INVALID, statusByToken["BAD_A"])
        assertEquals(CustomCodeCrossStatus.IN_ONLINE_CATALOG, statusByToken["online01"])
        assertEquals(CustomCodeCrossStatus.IN_CATALOG_EXPIRED, statusByToken["EXPIRED01"])
        assertEquals(CustomCodeCrossStatus.DUPLICATE_IN_INPUT, statusByToken["brandnew1"])
        assertEquals(CustomCodeCrossStatus.INVALID_FORMAT, statusByToken["xx"])
        assertEquals(CustomCodeCrossStatus.INVALID_FORMAT, statusByToken["INV@LID"])
        assertEquals(CustomCodeCrossStatus.NEW_READY, statusByToken["NewTwo_2"])

        // 账号隔离验证：used_a 在 acctB 下未被兑换，应标为 NEW_READY
        val resB = RedeemCodeCrossChecker.crossCheckCustomInput("used_a, USED_B", snapshot, acctB, nowMs)
        assertEquals(listOf("used_a"), resB.newCustomCodes)
        assertEquals(CustomCodeCrossStatus.NEW_READY, resB.items[0].status)
        assertEquals(CustomCodeCrossStatus.ALREADY_REDEEMED, resB.items[1].status)
    }

    @Test
    fun `isValidCodeFormat and crossCheckCustomInput accept 3 to 48 char codes aligned with RedeemCodeStore`() {
        val nowMs = utc8Millis(2026, 12, 20, 12, 0)
        val acct = requireNotNull(RedeemCodeSyncRepository.hashAccountUid("111222333"))
        val snapshot = RedeemSyncUiSnapshot(
            catalog = RedeemCatalogSnapshot(author = "Tester", source = RedeemCatalogSource.CACHE, codes = emptyList()),
            activeAccountHash = acct,
            knownAccountHashes = listOf(acct),
            recordsByAccount = emptyMap(),
            nowEpochMs = nowMs,
        )

        val len48 = "A".repeat(48)
        val len49 = "A".repeat(49)
        assertFalse(RedeemCodeCrossChecker.isValidCodeFormat("AB"))
        assertTrue(RedeemCodeCrossChecker.isValidCodeFormat("ABC"))
        assertTrue(RedeemCodeCrossChecker.isValidCodeFormat("a_1"))
        assertTrue(RedeemCodeCrossChecker.isValidCodeFormat(len48))
        assertFalse(RedeemCodeCrossChecker.isValidCodeFormat(len49))

        val res = RedeemCodeCrossChecker.crossCheckCustomInput("AB, ABC, a_1, $len48, $len49", snapshot, acct, nowMs)
        assertEquals(listOf("ABC", "a_1", len48), res.newCustomCodes)
        assertEquals(2, res.invalidFormatCount)
        val statusByToken = res.items.associate { it.rawToken to it.status }
        assertEquals(CustomCodeCrossStatus.INVALID_FORMAT, statusByToken["AB"])
        assertEquals(CustomCodeCrossStatus.NEW_READY, statusByToken["ABC"])
        assertEquals(CustomCodeCrossStatus.NEW_READY, statusByToken["a_1"])
        assertEquals(CustomCodeCrossStatus.NEW_READY, statusByToken[len48])
        assertEquals(CustomCodeCrossStatus.INVALID_FORMAT, statusByToken[len49])
    }

    @Test
    fun `listHistoricalCustomRedeemed excludes catalog entries and single rollback restores code cleanly`() {
        val bundled = File(tempFolder.root, "bundled.json").apply {
            writeText("""{"codes":["CATALOG01","CATALOG02"]}""", Charsets.UTF_8)
        }
        var now = 1_700_000_000_000L
        val repo = RedeemCodeSyncRepository(
            storageDir = File(tempFolder.root, "store"),
            okHttpClient = OkHttpClient(),
            bundledCodesFileProvider = { bundled },
            clockMillis = { now },
        )

        val acctA = requireNotNull(RedeemCodeSyncRepository.hashAccountUid("777888999"))
        val acctB = requireNotNull(RedeemCodeSyncRepository.hashAccountUid("222333444"))

        // 写入：1 条目录内码 + 2 条历史自定义码（acctA），以及 1 条 acctB 码
        repo.recordCodeOutcome(acctA, "CATALOG01", RedeemCodeOutcome.REDEEMED)
        now += 1000L
        repo.recordCodeOutcome(acctA, "HIST_OLD_01", RedeemCodeOutcome.REDEEMED)
        now += 1000L
        repo.recordCodeOutcome(acctA, "HIST_NEW_02", RedeemCodeOutcome.INVALID)
        now += 1000L
        repo.recordCodeOutcome(acctB, "HIST_OLD_01", RedeemCodeOutcome.REDEEMED)

        val snapBefore = repo.loadOfflineSnapshot()
        val historyA = RedeemCodeCrossChecker.listHistoricalCustomRedeemed(
            snapshot = snapBefore,
            accountHash = acctA,
            storedCustomCodes = listOf("hist_old_01"),
        )
        // CATALOG01 属于在线目录，不应混入历史自定义列表；按时间倒序 HIST_NEW_02 在前
        assertEquals(listOf("HIST_NEW_02", "HIST_OLD_01"), historyA.map { it.code })
        assertEquals(RedeemCodeOutcome.INVALID, historyA[0].outcome)
        assertFalse(historyA[0].inCustomStore)
        assertEquals(RedeemCodeOutcome.REDEEMED, historyA[1].outcome)
        assertTrue(historyA[1].inCustomStore)

        // 回滚前：HIST_OLD_01 在交叉检查中被标为 ALREADY_REDEEMED
        val checkBefore = RedeemCodeCrossChecker.crossCheckCustomInput("HIST_OLD_01", snapBefore, acctA)
        assertEquals(CustomCodeCrossStatus.ALREADY_REDEEMED, checkBefore.items.single().status)

        // 单条回滚移除 HIST_OLD_01（不影响 HIST_NEW_02、CATALOG01 或 acctB）
        val snapAfter = RedeemCodeCrossChecker.rollbackSingleRecord(repo, acctA, "hist_old_01")
        val historyAfter = RedeemCodeCrossChecker.listHistoricalCustomRedeemed(snapAfter, acctA)
        assertEquals(listOf("HIST_NEW_02"), historyAfter.map { it.code })
        assertTrue("CATALOG01 must remain recorded", "CATALOG01" in snapAfter.recordsFor(acctA))
        assertTrue("acctB record must remain isolated", "HIST_OLD_01" in snapAfter.recordsFor(acctB))

        // 回滚后即时交叉检查：HIST_OLD_01 立即恢复 NEW_READY，且离线重载保持一致
        val reloaded = repo.loadOfflineSnapshot()
        val checkAfter = RedeemCodeCrossChecker.crossCheckCustomInput("HIST_OLD_01", reloaded, acctA)
        assertEquals(CustomCodeCrossStatus.NEW_READY, checkAfter.items.single().status)
        assertEquals(listOf("HIST_OLD_01"), checkAfter.newCustomCodes)

        // 纯映射回滚辅助函数校验
        val mapAfter = RedeemCodeCrossChecker.rollbackSingleRecordFromMap(
            records = mapOf("A1" to RedeemCodeRecord("redeemed", 1L), "B2" to RedeemCodeRecord("redeemed", 2L)),
            code = "a1",
        )
        assertEquals(setOf("B2"), mapAfter.keys)
    }
}
