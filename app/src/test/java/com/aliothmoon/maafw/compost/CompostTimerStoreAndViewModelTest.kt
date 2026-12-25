package com.aliothmoon.maafw.compost

import com.aliothmoon.maafw.ui.compost.CompostTimerViewModel
import io.github.huanxin886.petitmeow.core.storage.AtomicFileStore
import java.io.File
import java.nio.file.Files
import org.junit.Assert.assertEquals
import org.junit.Assert.assertFalse
import org.junit.Assert.assertNotNull
import org.junit.Assert.assertNull
import org.junit.Assert.assertTrue
import org.junit.Test

class CompostTimerStoreAndViewModelTest {

    private fun tempDir(prefix: String): File =
        Files.createTempDirectory(prefix).toFile().apply { deleteOnExit() }

    @Test
    fun officialBagFormulaAndValidationMatchUpstreamSpec() {
        // 2 份与 10 份共享 160 分钟底线，50 份为 800 分钟，75 份为 1200 分钟
        assertEquals(160, CompostTimerSpec.expectedDurationMinutes(2))
        assertEquals(160, CompostTimerSpec.expectedDurationMinutes(10))
        assertEquals(800, CompostTimerSpec.expectedDurationMinutes(50))
        assertEquals(1200, CompostTimerSpec.expectedDurationMinutes(75))

        assertTrue(CompostTimerSpec.isValidOfficialBatch(2, 160))
        assertTrue(CompostTimerSpec.isValidOfficialBatch(50, 800))
        assertFalse(CompostTimerSpec.isValidOfficialBatch(17, 17 * 16))
        assertFalse(CompostTimerSpec.isValidOfficialBatch(50, 799))
        assertFalse(CompostTimerSpec.isValidOfficialBatch(80, 80 * 16))
    }

    @Test
    fun multiSlotPersistenceCountdownAndReloadRoundTrip() {
        val dir = tempDir("compost_multi_slot")
        var nowMs = 1_800_000_000_000L
        val store = CompostTimerStore(storageDir = dir, clock = { nowMs })

        val slot1 = store.startSlotBatch(slotIndex = 1, bags = 50, label = "North Bin", nowMs = nowMs)
        val slot2 = store.startSlotBatch(
            slotIndex = 2,
            bags = 20,
            label = "Midway Bin",
            durationMinutesOverride = 90,
            nowMs = nowMs,
        )
        assertNotNull(slot1)
        assertNotNull(slot2)
        assertEquals(800, slot1!!.durationMinutes)
        assertEquals(90, slot2!!.durationMinutes)
        assertEquals(2, store.snapshot().activeSlots.size)

        // 推进 30 分钟验证剩余秒数与进度
        nowMs += 30L * 60_000L
        assertEquals(60L * 60L, slot2.remainingSeconds(nowMs))
        assertEquals(33, slot2.progressPercent(nowMs))
        assertEquals(2, store.snapshot().runningCount(nowMs))

        // 重启重载验证落盘完整性
        val reloaded = CompostTimerStore(storageDir = dir, clock = { nowMs })
        assertEquals(2, reloaded.snapshot().activeSlots.size)
        assertEquals("North Bin", reloaded.snapshot().slotByIndex(1)?.label)
        assertEquals("Midway Bin", reloaded.snapshot().slotByIndex(2)?.label)

        // 覆盖同一槽位时旧记录自动转墓碑，仅保留最新一批
        val replaced = reloaded.startSlotBatch(slotIndex = 1, bags = 2, label = "Quick Bin", nowMs = nowMs)
        assertNotNull(replaced)
        assertEquals(2, reloaded.snapshot().activeSlots.size)
        assertEquals(replaced!!.id, reloaded.snapshot().slotByIndex(1)?.id)
    }

    @Test
    fun overdueClaimHappensOnceEvenWhenMutedAndAcrossRestart() {
        val dir = tempDir("compost_claim_once")
        var nowMs = 1_800_000_000_000L
        val store = CompostTimerStore(storageDir = dir, clock = { nowMs })

        val batch = store.startSlotBatch(slotIndex = 1, bags = 10, nowMs = nowMs)!!
        // 到期前 1ms 不认领
        assertTrue(store.claimDueSlots(batch.dueAtMs - 1L).isEmpty())

        // 到期后首次认领（未静音 -> 返回待通知列表）
        val due = store.claimDueSlots(batch.dueAtMs)
        assertEquals(1, due.size)
        assertEquals(batch.id, due.single().id)
        assertTrue(due.single().notified)

        // 重复认领与重启后再次认领均不得重复派发
        assertTrue(store.claimDueSlots(batch.dueAtMs + 60_000L).isEmpty())
        val reloaded = CompostTimerStore(storageDir = dir, clock = { batch.dueAtMs + 120_000L })
        assertTrue(reloaded.claimDueSlots(batch.dueAtMs + 120_000L).isEmpty())
        assertEquals(1, reloaded.snapshot().readyCount(batch.dueAtMs + 120_000L))

        // 静音状态下到期也必须原子标为 notified=true，取消静音后不得补发旧提醒
        assertTrue(reloaded.setReminderMuted(true))
        val mutedBatch = reloaded.startSlotBatch(slotIndex = 2, bags = 2, nowMs = batch.dueAtMs + 120_000L)!!
        assertTrue(reloaded.claimDueSlots(mutedBatch.dueAtMs + 1_000L).isEmpty())
        assertTrue(reloaded.setReminderMuted(false))
        assertTrue(reloaded.claimDueSlots(mutedBatch.dueAtMs + 2_000L).isEmpty())
        assertTrue(reloaded.snapshot().slotByIndex(2)!!.notified)
    }

    @Test
    fun upstreamEventReplayClockWindowAndTombstoneProtection() {
        val dir = tempDir("compost_event_guard")
        val nowMs = 1_800_000_000_000L
        val store = CompostTimerStore(storageDir = dir, clock = { nowMs })

        val badBags = CompostBatchStartEvent(
            id = CompostTimerSpec.newTimerId(),
            bags = 17,
            minutes = 17 * 16,
            startedAtMs = nowMs,
        )
        assertFalse(store.startOfficialBatchFromEvent(badBags, nowMs))

        val stale = CompostBatchStartEvent(
            id = CompostTimerSpec.newTimerId(),
            bags = 50,
            minutes = 800,
            startedAtMs = nowMs - 31_000L,
        )
        assertFalse(store.startOfficialBatchFromEvent(stale, nowMs))

        val first = CompostBatchStartEvent(
            id = CompostTimerSpec.newTimerId(),
            bags = 50,
            minutes = 800,
            startedAtMs = nowMs,
        )
        assertTrue(store.startOfficialBatchFromEvent(first, nowMs))
        // 同 ID 重复投递幂等拒绝
        assertFalse(store.startOfficialBatchFromEvent(first, nowMs))

        // 取消后写入墓碑，相同 ID 或更早事件不得复活
        assertTrue(store.clearSlot(first.id, nowMs + 500L))
        assertFalse(store.startOfficialBatchFromEvent(first, nowMs + 500L))
        assertNull(store.snapshot().slotByIndex(1))

        val newer = CompostBatchStartEvent(
            id = CompostTimerSpec.newTimerId(),
            bags = 25,
            minutes = 400,
            startedAtMs = nowMs + 1_000L,
        )
        assertTrue(store.startOfficialBatchFromEvent(newer, nowMs + 1_000L))
        assertEquals(newer.id, store.snapshot().slotByIndex(1)?.id)
    }

    @Test
    fun failClosedOnDualCorruptionAndBackupRecoveryOnPrimaryCorruption() {
        val dir = tempDir("compost_fail_closed")
        val nowMs = 1_800_000_000_000L
        val store = CompostTimerStore(storageDir = dir, clock = { nowMs })
        val created = store.startSlotBatch(slotIndex = 1, bags = 50, nowMs = nowMs)!!
        val primary = File(dir, CompostTimerStore.FILE_NAME)
        val backup = AtomicFileStore.backupFileFor(primary)
        assertTrue(primary.isFile)
        assertTrue(backup.isFile)

        // 1. 仅主文件损坏：自动从 .bak 恢复且不阻断后续写盘
        primary.writeText("{corrupted_json")
        val recovered = CompostTimerStore(storageDir = dir, clock = { nowMs + 1_000L })
        assertFalse(recovered.isPersistBlocked)
        assertEquals(created.id, recovered.snapshot().slotByIndex(1)?.id)
        assertNotNull(recovered.lastStorageError.value)

        // 2. 主备双损坏：改名隔离留证并进入 Fail-Closed 写阻断，禁止静默覆写归零
        primary.writeText("{bad_primary")
        backup.writeText("{bad_backup")
        val blocked = CompostTimerStore(storageDir = dir, clock = { nowMs + 2_000L })
        assertTrue(blocked.isPersistBlocked)
        assertTrue(blocked.snapshot().activeSlots.isEmpty())
        assertNull(blocked.startSlotBatch(slotIndex = 2, bags = 10, nowMs = nowMs + 3_000L))
        assertTrue(blocked.persistFailureCount >= 1)

        // 隔离留证文件存在
        val quarantineFiles = dir.listFiles()?.filter { ".corrupt." in it.name }.orEmpty()
        assertTrue(quarantineFiles.size >= 2)

        // 用户显式清空并解除保护后恢复可写
        assertTrue(blocked.clearAndUnblock(nowMs + 4_000L))
        assertFalse(blocked.isPersistBlocked)
        assertNotNull(blocked.startSlotBatch(slotIndex = 2, bags = 10, nowMs = nowMs + 5_000L))
    }

    @Test
    fun viewModelDispatchesDueNotificationOnceAndRecommendsFreeSlot() {
        val dir = tempDir("compost_vm_test")
        var nowMs = 1_800_000_000_000L
        val store = CompostTimerStore(storageDir = dir, clock = { nowMs })
        val notifiedIds = mutableListOf<String>()
        val fakeNotifier = object : CompostReminderGateway {
            override fun notifyBatchReady(slot: CompostSlotRecord): Boolean {
                notifiedIds.add(slot.id)
                return true
            }
        }
        val vm = CompostTimerViewModel(
            store = store,
            notifier = fakeNotifier,
            clock = { nowMs },
            autoTick = false,
        )

        assertEquals(1, vm.uiState.value.recommendedSlotIndex())
        assertTrue(vm.startBatch(slotIndex = 1, bags = 10, customDurationMinutes = 30))
        assertEquals(2, vm.uiState.value.recommendedSlotIndex())

        // 快进 31 分钟并检查到期
        nowMs += 31L * 60_000L
        assertEquals(1, vm.checkDueSlots(nowMs))
        assertEquals(1, notifiedIds.size)
        // 再次检查不会重复发送
        assertEquals(0, vm.checkDueSlots(nowMs + 1_000L))
        assertEquals(1, notifiedIds.size)
        assertEquals(1, vm.clearAllReady())
        assertTrue(vm.uiState.value.activeSlots.isEmpty())
    }

    @Test
    fun deferInitialLoadSkipsConstructorDiskReadAndProtectsPersistedSlotsOnEarlyWrite() {
        val dir = tempDir("compost_deferred_load")
        val nowMs = 1_800_000_000_000L
        val seed = CompostTimerStore(storageDir = dir, clock = { nowMs })
        val firstBatch = seed.startSlotBatch(slotIndex = 1, bags = 50, label = "Seed Bin", nowMs = nowMs)!!

        // 1. deferInitialLoad = true：构造阶段不读盘，isLoaded = false，claimDueSlots 不触发主线程同步 I/O
        val deferred = CompostTimerStore(storageDir = dir, clock = { nowMs }, deferInitialLoad = true)
        assertFalse(deferred.isLoaded)
        assertTrue(deferred.snapshot().activeSlots.isEmpty())
        assertTrue(deferred.claimDueSlots(firstBatch.dueAtMs + 60_000L).isEmpty())
        assertFalse(deferred.isLoaded)

        // 2. 显式 ensureLoaded() 后完整恢复磁盘状态
        deferred.ensureLoaded()
        assertTrue(deferred.isLoaded)
        assertEquals(firstBatch.id, deferred.snapshot().slotByIndex(1)?.id)
        assertEquals("Seed Bin", deferred.snapshot().slotByIndex(1)?.label)

        // 3. 若异步首载尚未完成前用户就触发写操作，先自动补读磁盘再写入，绝不覆写丢弃既有槽位
        val earlyWriter = CompostTimerStore(storageDir = dir, clock = { nowMs + 1_000L }, deferInitialLoad = true)
        assertFalse(earlyWriter.isLoaded)
        val secondBatch = earlyWriter.startSlotBatch(
            slotIndex = 2,
            bags = 10,
            label = "Second Bin",
            nowMs = nowMs + 1_000L,
        )
        assertNotNull(secondBatch)
        assertTrue(earlyWriter.isLoaded)
        assertEquals(2, earlyWriter.snapshot().activeSlots.size)
        assertEquals(firstBatch.id, earlyWriter.snapshot().slotByIndex(1)?.id)
        assertEquals(secondBatch!!.id, earlyWriter.snapshot().slotByIndex(2)?.id)
    }
}
