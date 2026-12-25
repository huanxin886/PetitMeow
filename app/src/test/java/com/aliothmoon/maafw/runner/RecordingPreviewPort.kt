package com.aliothmoon.maafw.runner

import android.view.Surface
import kotlinx.coroutines.flow.MutableStateFlow
import kotlinx.coroutines.flow.StateFlow

/** 只记调用次数：Surface 是平台类型，JVM 单测里不构造也不解引用 */
class RecordingPreviewPort : PreviewPort {
    override val markers: StateFlow<List<PreviewTouchMarker>> = MutableStateFlow(emptyList())
    override val surfaceEpoch: StateFlow<Int> = MutableStateFlow(0)
    val coordinateSourceFlow = MutableStateFlow(PreviewCoordinateSource())
    override val coordinateSource: StateFlow<PreviewCoordinateSource> = coordinateSourceFlow
    var resyncCount: Int = 0
        private set

    override suspend fun resyncCoordinateSource(): PreviewCoordinateSource {
        resyncCount++
        return coordinateSourceFlow.value
    }

    var attachCount: Int = 0
        private set
    var detachCount: Int = 0
        private set

    override fun attachSurface(surface: Surface) {
        attachCount++
    }

    override fun detachSurface() {
        detachCount++
    }

    val minIntervals = mutableListOf<Int>()
    override fun setMinIntervalMs(intervalMs: Int) {
        minIntervals += intervalMs
    }

    val heldStates = mutableListOf<Boolean>()
    override fun setHeld(held: Boolean) {
        heldStates += held
    }

    /** 预览上的手动触摸，按调用顺序记 */
    data class Touch(
        val x: Int,
        val y: Int,
        val action: String,
        val contact: Int,
        val displayGeneration: Long = -1L,
    )

    val touches = mutableListOf<Touch>()

    override fun touchDown(x: Int, y: Int, contact: Int, displayGeneration: Long) {
        touches += Touch(x, y, "down", contact, displayGeneration)
    }

    override fun touchMove(x: Int, y: Int, contact: Int, displayGeneration: Long) {
        touches += Touch(x, y, "move", contact, displayGeneration)
    }

    override fun touchUp(x: Int, y: Int, contact: Int, displayGeneration: Long) {
        touches += Touch(x, y, "up", contact, displayGeneration)
    }

    var targetAliveOnVirtualDisplay: Boolean = false
    val aliveCheckPackages = mutableListOf<String?>()

    var setPrimaryModeResult: Boolean = true
    var setPrimaryModeCount: Int = 0
        private set

    var migrateToPrimaryResult: Boolean = true
    val migrateCalls = mutableListOf<String?>()

    override suspend fun isTargetAliveOnVirtualDisplay(packageName: String?): Boolean {
        aliveCheckPackages += packageName
        return targetAliveOnVirtualDisplay
    }

    override suspend fun setVirtualDisplayModePrimary(): Boolean {
        setPrimaryModeCount++
        return setPrimaryModeResult
    }

    override suspend fun migrateAppToPrimaryDisplay(packageName: String?): Boolean {
        migrateCalls += packageName
        return migrateToPrimaryResult
    }
}
