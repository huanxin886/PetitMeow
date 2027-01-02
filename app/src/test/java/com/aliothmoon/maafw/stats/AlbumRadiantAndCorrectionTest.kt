package com.aliothmoon.maafw.stats

import com.aliothmoon.maafw.runner.ParsedMetricPayload
import java.io.File
import java.nio.file.Files
import java.util.Base64
import org.junit.Assert.assertEquals
import org.junit.Assert.assertFalse
import org.junit.Assert.assertNotNull
import org.junit.Assert.assertNull
import org.junit.Assert.assertTrue
import org.junit.Test

/**
 * PR #1898 + #1917 定向单测：
 * - 按账号持久化生物焕彩集合、焕彩隐含已收集、取消焕彩保留收集、光效开关持久化；
 * - 取消收集（单项、按组批量、同步过期清理）遇到已焕彩生物时先保护拦截，显式解除后原子生效；
 * - 万象收藏同步解析 `radiant_species` 与 `unmatched_crops`，严格校验 JPEG 魔数/大小上限与每页签 32 张上限；
 * - 对照单格原图更正名称（候选匹配、不存在拦截、同批去重、历史纠错无 MAX 仅补收集且置 guessed、
 *   历史纠错遇 MAX 预填名称并必须复核确认后才补记焕彩）。
 */
class AlbumRadiantAndCorrectionTest {

    private fun loadRepoCatalog(): HarvestCatalog {
        val candidates = listOf(
            File("src/main/assets/data/harvest_catalog.json"),
            File("app/src/main/assets/data/harvest_catalog.json"),
            File("../app/src/main/assets/data/harvest_catalog.json"),
        )
        val file = candidates.firstOrNull { it.exists() }
            ?: error("harvest_catalog.json not found")
        return HarvestCatalog.fromFile(file)
    }

    private fun tempDir(prefix: String = "album_radiant_test_"): File =
        Files.createTempDirectory(prefix).toFile().apply { deleteOnExit() }

    private fun validJpegBase64(bodyBytes: Int = 32): String {
        val raw = ByteArray(bodyBytes.coerceAtLeast(16))
        raw[0] = 0xFF.toByte()
        raw[1] = 0xD8.toByte()
        raw[2] = 0xFF.toByte()
        raw[3] = 0xE0.toByte()
        for (i in 4 until raw.size - 2) {
            raw[i] = (i and 0x7F).toByte()
        }
        raw[raw.size - 2] = 0xFF.toByte()
        raw[raw.size - 1] = 0xD9.toByte()
        return Base64.getEncoder().encodeToString(raw)
    }

    @Test
    fun radiantMarkImpliesCollectedAndPersistsPerAccountWithGlowToggle() {
        val catalog = loadRepoCatalog()
        val dirAcctA = tempDir("acct_a_")
        val dirAcctB = tempDir("acct_b_")
        val storeA = AlbumProgressStore(dirAcctA, catalog)
        val storeB = AlbumProgressStore(dirAcctB, catalog)

        val fish = catalog.species.first { it.harvestKind == HarvestKind.FISH }
        assertFalse(fish.id in storeA.state.value.collectedIds)
        assertFalse(fish.id in storeA.state.value.radiantSpeciesIds)

        // 标记焕彩自动补记已收集
        assertTrue(storeA.toggleRadiant(fish.id))
        assertTrue(fish.id in storeA.state.value.radiantSpeciesIds)
        assertTrue(fish.id in storeA.state.value.collectedIds)
        assertEquals(1, storeA.state.value.radiantCount)
        assertTrue(storeA.state.value.radiantGlowEnabled)

        // 账号隔离：B 账号不受影响
        assertEquals(0, storeB.state.value.radiantCount)
        assertFalse(fish.id in storeB.state.value.collectedIds)

        // 关闭光效仅关闭动效开关，双星记录完整保留
        storeA.setRadiantGlowEnabled(false)
        assertFalse(storeA.state.value.radiantGlowEnabled)
        assertTrue(fish.id in storeA.state.value.radiantSpeciesIds)

        // 重载后持久化完整恢复
        val reloadedA = AlbumProgressStore(dirAcctA, catalog)
        assertTrue(fish.id in reloadedA.state.value.radiantSpeciesIds)
        assertTrue(fish.id in reloadedA.state.value.collectedIds)
        assertFalse(reloadedA.state.value.radiantGlowEnabled)

        // 取消焕彩保留收集记录
        assertFalse(reloadedA.toggleRadiant(fish.id))
        assertFalse(fish.id in reloadedA.state.value.radiantSpeciesIds)
        assertTrue(fish.id in reloadedA.state.value.collectedIds)
    }

    @Test
    fun uncollectGuardProtectsRadiantSpeciesForSingleBatchAndStaleSync() {
        val catalog = loadRepoCatalog()
        val store = AlbumProgressStore(tempDir(), catalog)
        val fishList = catalog.speciesByKind(HarvestKind.FISH)
        val radiantFish = fishList[0]
        val normalFish = fishList[1]
        val fishKnownCount = fishList.size

        store.setRadiant(radiantFish.id, true)
        store.toggleCollected(normalFish.id)

        // 1. 直接 toggleCollected 不会静默移除已焕彩生物
        assertTrue(store.toggleCollected(radiantFish.id))
        assertTrue(radiantFish.id in store.state.value.collectedIds)
        assertTrue(radiantFish.id in store.state.value.radiantSpeciesIds)

        // 2. 带保护单项取消：先拦截并返回 BlockedByRadiant
        val blockedSingle = store.requestUncollect(listOf(radiantFish.id), releaseRadiant = false)
        assertTrue(blockedSingle is AlbumUncollectGuardResult.BlockedByRadiant)
        assertEquals(
            setOf(radiantFish.id),
            (blockedSingle as AlbumUncollectGuardResult.BlockedByRadiant).protectedSpeciesIds,
        )
        assertTrue(radiantFish.id in store.state.value.collectedIds)

        // 3. 按分组批量取消同样受焕彩保护
        val blockedSet = store.uncollectSetWithGuard(radiantFish.set, releaseRadiant = false)
        assertTrue(blockedSet is AlbumUncollectGuardResult.BlockedByRadiant)
        assertTrue(radiantFish.id in (blockedSet as AlbumUncollectGuardResult.BlockedByRadiant).protectedSpeciesIds)

        // 4. 同步过期清理（5-gate 全过）：已焕彩生物不列入 stale，仅普通生物列入 stale
        val proposal = store.evaluateSafeSync(
            reports = listOf(
                AlbumTabSyncReport(
                    tabKey = "fish",
                    reportedCount = 0,
                    reportedTotal = fishKnownCount,
                    matchedNames = emptyList(),
                    guessed = false,
                ),
            ),
            accountCertain = true,
            preScanMarkedIds = setOf(radiantFish.id, normalFish.id),
        )
        assertFalse(radiantFish.id in proposal.stale)
        assertTrue(normalFish.id in proposal.stale)

        // 5. 写入时二次复查：即使误传 radiantFish.id 进 confirmStaleCleanup 也不会被静默删除
        val staleRes = store.confirmStaleCleanup(
            toRemove = setOf(radiantFish.id, normalFish.id),
            toKeep = emptySet(),
        )
        assertTrue(staleRes.persisted)
        assertEquals(1, staleRes.removedCount)
        assertTrue(radiantFish.id in store.state.value.collectedIds)
        assertFalse(normalFish.id in store.state.value.collectedIds)

        // 6. 显式确认解除焕彩保护后，单次原子移除焕彩与收集
        val confirmed = store.requestUncollect(listOf(radiantFish.id), releaseRadiant = true)
        assertTrue(confirmed is AlbumUncollectGuardResult.Applied)
        assertEquals(1, (confirmed as AlbumUncollectGuardResult.Applied).removedCount)
        assertFalse(radiantFish.id in store.state.value.radiantSpeciesIds)
        assertFalse(radiantFish.id in store.state.value.collectedIds)
    }

    @Test
    fun handbookGroupsFilterByRadiantWhilePreservingSlotNumbers() {
        val catalog = loadRepoCatalog()
        val store = AlbumProgressStore(tempDir(), catalog)
        val firstGroup = store.buildHandbookGroups().first()
        val targetSlot = firstGroup.visibleSlots[1]
        store.setRadiant(targetSlot.species.id, true)

        val onlyRadiant = store.buildHandbookGroups(
            kindFilter = firstGroup.kind,
            radiantFilter = AlbumRadiantFilter.RADIANT,
        )
        assertEquals(1, onlyRadiant.size)
        assertEquals(1, onlyRadiant.first().radiantInSet)
        assertEquals(firstGroup.totalInSet, onlyRadiant.first().totalInSet)
        assertEquals(1, onlyRadiant.first().visibleSlots.size)
        assertEquals(targetSlot.slotNumber, onlyRadiant.first().visibleSlots.first().slotNumber)
        assertTrue(onlyRadiant.first().visibleSlots.first().radiant)

        val nonRadiant = store.buildHandbookGroups(
            kindFilter = firstGroup.kind,
            radiantFilter = AlbumRadiantFilter.NON_RADIANT,
        ).first { it.set.id == firstGroup.set.id }
        assertFalse(nonRadiant.visibleSlots.any { it.species.id == targetSlot.species.id })
    }

    @Test
    fun cropValidatorRejectsBadMagicOversizedBase64AndUidText() {
        val good = validJpegBase64(64)
        assertTrue(AlbumCropValidator.isValidJpegBase64(good))
        assertNotNull(AlbumCropValidator.validateAndDecodeJpegBase64(good))

        // 非 JPEG 魔数（PNG 头）必须拒绝
        val pngBytes = ByteArray(32).apply {
            this[0] = 0x89.toByte()
            this[1] = 0x50.toByte()
            this[2] = 0x4E.toByte()
            this[3] = 0x47.toByte()
            this[30] = 0xFF.toByte()
            this[31] = 0xD9.toByte()
        }
        assertFalse(AlbumCropValidator.isValidJpegBase64(Base64.getEncoder().encodeToString(pngBytes)))

        // 缺少 EOI (FF D9) 必须拒绝
        val noEoi = ByteArray(32).apply {
            this[0] = 0xFF.toByte()
            this[1] = 0xD8.toByte()
            this[2] = 0xFF.toByte()
        }
        assertFalse(AlbumCropValidator.isValidJpegBase64(Base64.getEncoder().encodeToString(noEoi)))

        // 超出 24 KiB 上限必须拒绝
        val oversized = ByteArray(AlbumCropValidator.MAX_JPEG_BYTES + 16).apply {
            this[0] = 0xFF.toByte()
            this[1] = 0xD8.toByte()
            this[2] = 0xFF.toByte()
            this[size - 2] = 0xFF.toByte()
            this[size - 1] = 0xD9.toByte()
        }
        assertFalse(AlbumCropValidator.isValidJpegBase64(Base64.getEncoder().encodeToString(oversized)))

        // 非法 Base64 字符必须拒绝
        assertNull(AlbumCropValidator.validateAndDecodeJpegBase64("!!!not_base64!!!"))
        assertFalse(AlbumCropValidator.isValidCropDimensions(1280, 720))
        assertTrue(AlbumCropValidator.isValidCropDimensions(120, 128))
        assertTrue(AlbumCropValidator.containsPlainNineDigitUid("UID:500000001"))
        assertFalse(AlbumCropValidator.containsPlainNineDigitUid("2草鱼"))
    }

    @Test
    fun syncMetricParsesRadiantCaps32CropsPerTabAndEnforcesHistoryMaxReview() {
        val catalog = loadRepoCatalog()
        val dir = tempDir()
        val store = AlbumProgressStore(dir, catalog)
        val fishList = catalog.speciesByKind(HarvestKind.FISH)
        val fishA = fishList[0]
        val fishB = fishList[1]
        val fishC = fishList[2]
        val goodJpeg = validJpegBase64(48)

        // 先对 fishB 写入普通历史更正映射 "2${fishB.name}" -> fishB.id
        // 并对 fishC 写入历史更正映射 "2${fishC.name}" -> fishC.id
        assertTrue(store.recordOcrCorrection("fish", "2${fishB.name}", fishB.id))
        assertTrue(store.recordOcrCorrection("fish", "2${fishC.name}", fishC.id))

        // 构造包含：1) 正常识别焕彩 fishA；2) 历史纠错无 MAX 的 fishB；3) 历史纠错遇 MAX 的 fishC；
        // 4) 35 条新增未命中单格 + 1 条伪造 PNG 载荷，验证最终校验过滤与每页签 32 张上限
        val extraCropsJson = buildString {
            append("""{"tab":"fish","raw_text":"2${fishB.name}","has_max":false,"width":110,"height":120,"jpeg_base64":"$goodJpeg"},""")
            append("""{"tab":"fish","raw_text":"2${fishC.name}","has_max":true,"width":110,"height":120,"jpeg_base64":"$goodJpeg"},""")
            append("""{"tab":"fish","raw_text":"malicious_png","has_max":false,"width":110,"height":120,"jpeg_base64":"iVBORw0KGgoAAAANSUhEUgAAAAEAAAABCAYAAAAfFcSJAAAADUlEQVR42mNk"},""")
            for (i in 0 until 35) {
                if (i > 0) append(",")
                append("""{"tab":"fish","raw_text":"bad_ocr_$i","has_max":false,"width":110,"height":120,"jpeg_base64":"$goodJpeg"}""")
            }
        }
        val metricJson = """
            {
              "phase": "album_sync_done",
              "categories": "fish",
              "skipped": "shore",
              "names": "${fishA.name}",
              "overwrite": false,
              "account_certain": true,
              "guessed": false,
              "total": ${fishList.size},
              "radiant_species": ["${fishA.name}"],
              "unmatched_crops": [$extraCropsJson],
              "tabs": {
                "fish": {
                  "count": 1,
                  "total": ${fishList.size},
                  "guessed": false,
                  "names": ["${fishA.name}"],
                  "radiant_species": ["${fishA.name}"]
                }
              }
            }
        """.trimIndent()

        store.onMetric(
            ParsedMetricPayload(
                phase = AlbumProgressStore.PHASE_ALBUM_SYNC_DONE,
                extras = mapOf("categories" to "fish", "skipped" to "shore", "account_certain" to "true"),
                rawJson = metricJson,
            ),
        )

        val snap = store.state.value
        // fishA 直接补记收集 + 焕彩
        assertTrue(fishA.id in snap.collectedIds)
        assertTrue(fishA.id in snap.radiantSpeciesIds)

        // fishB 历史纠错无 MAX：自动补记收集但不标焕彩，且对应页签被置 guessed 避免触发误删 stale
        assertTrue(fishB.id in snap.collectedIds)
        assertFalse(fishB.id in snap.radiantSpeciesIds)
        assertNull(store.pendingProposal.value)

        // fishC 历史纠错遇 MAX：绝不自动补记收集/焕彩，而是预填名称等待人工复核
        assertFalse(fishC.id in snap.collectedIds)
        assertFalse(fishC.id in snap.radiantSpeciesIds)
        val maxCrop = snap.recentReviewCrops.firstOrNull { it.rawText == "2${fishC.name}" }
        assertNotNull(maxCrop)
        assertEquals(fishC.name, maxCrop!!.prefilledHistoryName)
        assertTrue(maxCrop.requiresMaxReview)
        assertTrue(maxCrop.hasMaxBadge)

        // 每页签单格原图严格封顶 32 张，恶意 PNG 已被丢弃
        assertEquals(AlbumCropValidator.MAX_CROPS_PER_TAB, snap.recentReviewCrops.size)
        assertFalse(snap.recentReviewCrops.any { it.rawText == "malicious_png" })
        assertEquals(listOf("shore"), snap.lastSyncSummary?.skippedTabs)
        assertEquals(1, snap.lastSyncSummary?.addedRadiantCount)

        // 1. 不存在的名称必须报错暂停提交
        val notFound = store.applyCropCorrection(maxCrop.id, "不存在的错误鱼名XYZ", confirmRadiant = true)
        assertTrue(notFound is AlbumCropCorrectionResult.NotFound)

        // 2. 同批重复提交同一物种必须报错
        val duplicate = store.applyCropCorrection(
            cropId = maxCrop.id,
            inputName = fishC.name,
            confirmRadiant = true,
            usedInBatchIds = setOf(fishC.id),
        )
        assertTrue(duplicate is AlbumCropCorrectionResult.DuplicateInBatch)

        // 3. 未传 confirmRadiant=true 时返回 RequiresMaxReviewConfirmation，不修改状态
        val needsConfirm = store.applyCropCorrection(maxCrop.id, fishC.name, confirmRadiant = false)
        assertTrue(needsConfirm is AlbumCropCorrectionResult.RequiresMaxReviewConfirmation)
        assertFalse(fishC.id in store.state.value.radiantSpeciesIds)

        // 4. 显式 confirmRadiant=true（「应用并复核」）后补记收集与焕彩并移出待核对列表
        val applied = store.applyCropCorrection(maxCrop.id, fishC.name, confirmRadiant = true)
        assertTrue(applied is AlbumCropCorrectionResult.Applied)
        applied as AlbumCropCorrectionResult.Applied
        assertEquals(fishC.id, applied.speciesId)
        assertTrue(applied.addedCollected)
        assertTrue(applied.addedRadiant)
        assertTrue(fishC.id in store.state.value.collectedIds)
        assertTrue(fishC.id in store.state.value.radiantSpeciesIds)
        assertFalse(store.state.value.recentReviewCrops.any { it.id == maxCrop.id })

        // 5. 清空输入提交视为跳过该项，不标记任何物种
        val nextCrop = store.state.value.recentReviewCrops.first()
        val skipped = store.applyCropCorrection(nextCrop.id, "   ", confirmRadiant = false)
        assertTrue(skipped is AlbumCropCorrectionResult.Skipped)
        assertFalse(store.state.value.recentReviewCrops.any { it.id == nextCrop.id })

        // 6. 候选名称推荐能从「2<鱼名>」精确召回对应物种
        val candidates = store.suggestSpeciesCandidates("2${fishA.name}", tab = "fish")
        assertTrue(candidates.isNotEmpty())
        assertEquals(fishA.id, candidates.first().id)

        // 7. 再次重载校验持久化完整性
        val reloaded = AlbumProgressStore(dir, catalog)
        assertTrue(fishA.id in reloaded.state.value.radiantSpeciesIds)
        assertTrue(fishC.id in reloaded.state.value.radiantSpeciesIds)
        assertEquals(fishB.id, reloaded.state.value.ocrCorrections["fish:2${fishB.name.lowercase()}"])
    }

    @Test
    fun distinctJpegCropsWithSameRawTextDoNotCollideOnCropId() {
        val catalog = loadRepoCatalog()
        val store = AlbumProgressStore(tempDir("album_crop_hash_"), catalog)
        val jpegA = validJpegBase64(32)
        val jpegB = validJpegBase64(48) // 不同字节长度 -> 不同 SHA-256 哈希
        val fishList = catalog.speciesByKind(HarvestKind.FISH)

        val metricJson = """
            {
              "phase": "album_sync_done",
              "categories": "fish",
              "account_certain": true,
              "guessed": false,
              "total": ${fishList.size},
              "unmatched_crops": [
                {"tab":"fish","raw_text":"2鱼","has_max":false,"width":110,"height":120,"jpeg_base64":"$jpegA"},
                {"tab":"fish","raw_text":"2鱼","has_max":false,"width":110,"height":120,"jpeg_base64":"$jpegB"},
                {"tab":"fish","raw_text":"2鱼","has_max":false,"width":110,"height":120,"jpeg_base64":"$jpegA"}
              ]
            }
        """.trimIndent()

        store.onMetric(
            ParsedMetricPayload(
                phase = AlbumProgressStore.PHASE_ALBUM_SYNC_DONE,
                extras = mapOf("categories" to "fish", "account_certain" to "true"),
                rawJson = metricJson,
            ),
        )

        val crops = store.state.value.recentReviewCrops
        // 两张不同原图均应保留（不同 cropId），第三张与第一张同图同文本自动去重
        assertEquals(2, crops.size)
        assertEquals(2, crops.map { it.id }.toSet().size)
        assertEquals(setOf(jpegA, jpegB), crops.map { it.jpegBase64 }.toSet())
    }

    @Test
    fun pr1917_unmarkBeforeGuardProtectsNewlyMarkedAndReMarkedItemsAcrossReloadAndConfirm() {
        val catalog = loadRepoCatalog()
        val dir = tempDir("album_unmark_before_")
        var nowMs = 1_000L
        val store = AlbumProgressStore(dir, catalog, clock = { nowMs })
        val fishList = catalog.speciesByKind(HarvestKind.FISH)
        val fishOld = fishList[0]
        val fishRemarked = fishList[1]
        val fishRadiant = fishList[2]
        val fishNewAfterScan = fishList[3]

        // 1. t=1000 标记 3 条生物，重复标记不覆盖原始时间戳
        store.setCollectedBatch(listOf(fishOld.id, fishRemarked.id, fishRadiant.id), true)
        assertEquals(1_000L, store.getCollectedAtMs(fishOld.id))
        nowMs = 1_500L
        store.setCollectedBatch(listOf(fishOld.id), true)
        assertEquals(1_000L, store.getCollectedAtMs(fishOld.id))

        // 2. t=2000 扫描启动（unmarkBeforeMs = 2000L）
        nowMs = 2_000L
        val preScan = store.capturePreScanSnapshot(scanStartedAtMs = nowMs)

        // 3. t=2500 扫描中途/延迟期间：用户取消并重新标记 fishRemarked、标记 fishRadiant 为焕彩、新增 fishNewAfterScan
        nowMs = 2_500L
        assertFalse(store.toggleCollected(fishRemarked.id))
        assertTrue(store.toggleCollected(fishRemarked.id))
        assertEquals(2_500L, store.getCollectedAtMs(fishRemarked.id))
        assertTrue(store.setRadiant(fishRadiant.id, true))
        assertTrue(store.toggleCollected(fishNewAfterScan.id))
        assertEquals(2_500L, store.getCollectedAtMs(fishNewAfterScan.id))

        // 4. 即使重启重载，`collectedAtMs` 已持久化，迟到扫描携 `unmarkBeforeMs = 2000L` 仍精准护栏
        val reloaded = AlbumProgressStore(dir, catalog, clock = { nowMs })
        assertEquals(1_000L, reloaded.getCollectedAtMs(fishOld.id))
        assertEquals(2_500L, reloaded.getCollectedAtMs(fishRemarked.id))

        val proposal = reloaded.applySafeSync(
            reports = listOf(
                AlbumTabSyncReport(
                    tabKey = "fish",
                    reportedCount = 0,
                    reportedTotal = fishList.size,
                    matchedNames = emptyList(),
                ),
            ),
            accountCertain = true,
            preScanMarkedIds = preScan + fishNewAfterScan.id,
            unmarkBeforeMs = 2_000L,
        )
        assertEquals(2_000L, proposal.unmarkBeforeMs)
        assertEquals(setOf(fishOld.id), proposal.stale)
        assertFalse(fishRemarked.id in proposal.stale)
        assertFalse(fishRadiant.id in proposal.stale)
        assertFalse(fishNewAfterScan.id in proposal.stale)

        // 5. 写锁内二次复核：即使调用方把 4 条全传入 confirmStaleCleanup，也只移除早于 unmarkBefore 且未焕彩的 fishOld
        val cleanup = reloaded.confirmStaleCleanup(
            toRemove = setOf(fishOld.id, fishRemarked.id, fishRadiant.id, fishNewAfterScan.id),
            toKeep = emptySet(),
            unmarkBeforeMs = 2_000L,
        )
        assertTrue(cleanup.persisted)
        assertEquals(1, cleanup.removedCount)
        assertFalse(fishOld.id in reloaded.state.value.collectedIds)
        assertTrue(fishRemarked.id in reloaded.state.value.collectedIds)
        assertTrue(fishRadiant.id in reloaded.state.value.collectedIds)
        assertTrue(fishRadiant.id in reloaded.state.value.radiantSpeciesIds)
        assertTrue(fishNewAfterScan.id in reloaded.state.value.collectedIds)
        assertNull(reloaded.pendingProposal.value)
    }

    @Test
    fun pr1917_confirmStaleCleanupRechecksPostProposalManualRemarkUnderLock() {
        val catalog = loadRepoCatalog()
        var nowMs = 1_000L
        val store = AlbumProgressStore(tempDir("album_confirm_recheck_"), catalog, clock = { nowMs })
        val fishList = catalog.speciesByKind(HarvestKind.FISH)
        val fishA = fishList[0]
        val fishB = fishList[1]

        store.setCollectedBatch(listOf(fishA.id, fishB.id), true)
        nowMs = 2_000L
        val preScan = store.capturePreScanSnapshot(scanStartedAtMs = nowMs)

        // 扫描结束提出 fishA & fishB 待清理（携带 unmarkBeforeMs = 2000L）
        nowMs = 3_000L
        val proposal = store.applySafeSync(
            reports = listOf(
                AlbumTabSyncReport(
                    tabKey = "fish",
                    reportedCount = 0,
                    reportedTotal = fishList.size,
                    matchedNames = emptyList(),
                ),
            ),
            accountCertain = true,
            preScanMarkedIds = preScan,
        )
        assertEquals(setOf(fishA.id, fishB.id), proposal.stale)
        assertEquals(2_000L, proposal.unmarkBeforeMs)

        // 用户在确认弹窗停留期间手动取消再重标 fishB（时间戳变为 3500 >= 2000）
        nowMs = 3_500L
        store.toggleCollected(fishB.id)
        store.toggleCollected(fishB.id)

        // 随后直接点确认（不显式传 unmarkBeforeMs，沿用 pendingProposal.unmarkBeforeMs）：fishB 被护栏保护
        val res = store.confirmStaleCleanup(
            toRemove = setOf(fishA.id, fishB.id),
            toKeep = emptySet(),
        )
        assertTrue(res.persisted)
        assertEquals(1, res.removedCount)
        assertFalse(fishA.id in store.state.value.collectedIds)
        assertTrue(fishB.id in store.state.value.collectedIds)
        assertNull(store.pendingProposal.value)
    }

    @Test
    fun pr1917_onMetricHonorsUnmarkBeforeMsFromAsyncDonePayload() {
        val catalog = loadRepoCatalog()
        var nowMs = 1_000L
        val store = AlbumProgressStore(tempDir("album_metric_unmark_"), catalog, clock = { nowMs })
        val fishList = catalog.speciesByKind(HarvestKind.FISH)
        val fishOld = fishList[0]
        val fishRecent = fishList[1]

        store.toggleCollected(fishOld.id)
        nowMs = 3_000L
        store.toggleCollected(fishRecent.id)

        // 迟到的异步扫描结果上报 scan_started_at_ms = 2000：仅 fishOld 进入 stale，fishRecent 受保护
        val doneJson = """
            {
              "phase": "album_sync_done",
              "categories": "fish",
              "account_certain": true,
              "guessed": false,
              "unmark_before_ms": 2000,
              "total": ${fishList.size},
              "tabs": {
                "fish": {
                  "count": 0,
                  "total": ${fishList.size},
                  "guessed": false,
                  "names": []
                }
              }
            }
        """.trimIndent()
        store.onMetric(
            ParsedMetricPayload(
                phase = AlbumProgressStore.PHASE_ALBUM_SYNC_DONE,
                extras = mapOf("categories" to "fish", "account_certain" to "true"),
                rawJson = doneJson,
            ),
        )

        val pending = store.pendingProposal.value
        assertNotNull(pending)
        assertEquals(2_000L, pending!!.unmarkBeforeMs)
        assertEquals(setOf(fishOld.id), pending.stale)
        assertFalse(fishRecent.id in pending.stale)
    }
}
