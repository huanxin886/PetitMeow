package com.aliothmoon.maafw.session

import com.aliothmoon.maafw.runner.PreviewPort
import kotlinx.coroutines.CancellationException
import kotlinx.coroutines.CoroutineScope
import kotlinx.coroutines.channels.Channel
import kotlinx.coroutines.launch
import timber.log.Timber

/**
 * 虚拟屏手操触摸独立派发器：
 * 1. 与 `SessionViewModel.intents` 串行主通道完全脱钩，避免截帧/写盘等挂起 Intent 卡住手操响应；
 * 2. 在连续 `MOVE` 段内按 `contact` 原地合并积压中间坐标，仅向远端注入最新坐标；
 * 3. 任何 `DOWN` / `UP` 均作为严格顺序屏障，绝不丢弃、绝不跨离散事件或跨 `contact` 乱序。
 */
internal class PreviewTouchDispatcher(
    scope: CoroutineScope,
    private val previewPort: PreviewPort,
    private val onError: (SessionIntent.PreviewTouch, Throwable) -> Unit = { event, err ->
        Timber.e(err, "preview touch dispatch failed: %s", event)
    },
) {
    private class QueuedTouch(
        var x: Int,
        var y: Int,
        val action: PreviewTouchAction,
        val contact: Int,
        val displayGeneration: Long,
    )

    private val lock = Any()
    private val queue = ArrayDeque<QueuedTouch>()
    private val coalescableMoves = HashMap<Int, QueuedTouch>()
    private val activeContacts = HashSet<Int>()
    private val wakeSignal = Channel<Unit>(Channel.CONFLATED)

    init {
        scope.launch {
            for (ignored in wakeSignal) {
                drain()
            }
        }
    }

    fun enqueue(event: SessionIntent.PreviewTouch) {
        synchronized(lock) {
            if (event.action == PreviewTouchAction.Move) {
                val existing = coalescableMoves[event.contact]
                if (existing != null && existing.displayGeneration == event.displayGeneration) {
                    existing.x = event.x
                    existing.y = event.y
                    return
                }
                if (existing != null) {
                    // 代次变化视为顺序屏障，不跨 displayGeneration 合并坐标
                    coalescableMoves.clear()
                }
                val node = QueuedTouch(event.x, event.y, event.action, event.contact, event.displayGeneration)
                queue.addLast(node)
                coalescableMoves[event.contact] = node
            } else {
                // DOWN / UP 建立顺序屏障，防止后续 MOVE 合并到离散边界之前破坏手势时序
                coalescableMoves.clear()
                queue.addLast(QueuedTouch(event.x, event.y, event.action, event.contact, event.displayGeneration))
            }
        }
        wakeSignal.trySend(Unit)
    }

    internal fun pendingCountForTest(): Int = synchronized(lock) { queue.size }

    private fun pollNext(): SessionIntent.PreviewTouch? = synchronized(lock) {
        val node = queue.removeFirstOrNull() ?: return null
        if (node.action == PreviewTouchAction.Move && coalescableMoves[node.contact] === node) {
            coalescableMoves.remove(node.contact)
        }
        SessionIntent.PreviewTouch(node.x, node.y, node.action, node.contact, node.displayGeneration)
    }

    internal fun clearActiveContacts() {
        val hadContacts = synchronized(lock) {
            queue.clear()
            coalescableMoves.clear()
            activeContacts.isNotEmpty().also { activeContacts.clear() }
        }
        if (hadContacts) {
            runCatching { previewPort.notifyPreviewTouchActive(false) }
        }
    }

    private fun isStaleGeneration(displayGeneration: Long): Boolean {
        if (displayGeneration < 0L) return false
        val activeGeneration = previewPort.coordinateSource.value.displayGeneration
        return displayGeneration != activeGeneration
    }

    internal fun drain() {
        while (true) {
            val event = pollNext() ?: return
            try {
                if (isStaleGeneration(event.displayGeneration)) {
                    // 08-G: 丢弃旧 displayGeneration 触摸，同时若为 UP 需清理本地活跃触点计数
                    if (event.action == PreviewTouchAction.Up) {
                        val nowEmpty = synchronized(lock) {
                            activeContacts.remove(event.contact) && activeContacts.isEmpty()
                        }
                        if (nowEmpty) {
                            runCatching { previewPort.notifyPreviewTouchActive(false) }
                        }
                    }
                    continue
                }
                when (event.action) {
                    PreviewTouchAction.Down -> {
                        val firstContact = synchronized(lock) {
                            val wasEmpty = activeContacts.isEmpty()
                            activeContacts.add(event.contact)
                            wasEmpty
                        }
                        if (firstContact) {
                            runCatching { previewPort.notifyPreviewTouchActive(true) }
                        }
                        previewPort.touchDown(event.x, event.y, event.contact, event.displayGeneration)
                    }

                    PreviewTouchAction.Move ->
                        previewPort.touchMove(event.x, event.y, event.contact, event.displayGeneration)

                    PreviewTouchAction.Up -> {
                        try {
                            previewPort.touchUp(event.x, event.y, event.contact, event.displayGeneration)
                        } finally {
                            val nowEmpty = synchronized(lock) {
                                activeContacts.remove(event.contact)
                                activeContacts.isEmpty()
                            }
                            if (nowEmpty) {
                                runCatching { previewPort.notifyPreviewTouchActive(false) }
                            }
                        }
                    }
                }
            } catch (cancellation: CancellationException) {
                throw cancellation
            } catch (t: Throwable) {
                onError(event, t)
            }
        }
    }
}
