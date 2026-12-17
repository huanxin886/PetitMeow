package com.aliothmoon.maafw.ui.tasks

import android.os.Build
import android.os.RemoteException
import android.view.MotionEvent
import android.view.Surface
import androidx.compose.ui.geometry.Offset
import androidx.compose.ui.unit.IntOffset
import androidx.compose.ui.unit.IntSize
import com.aliothmoon.maafw.ITouchEventCallback
import com.aliothmoon.maafw.domain.RemoteBackend
import com.aliothmoon.maafw.privileged.FakePrivilegedService
import com.aliothmoon.maafw.privileged.FakePrivilegedServicePort
import com.aliothmoon.maafw.privileged.PrivilegedServiceState
import com.aliothmoon.maafw.privileged.WatchdogState
import com.aliothmoon.maafw.runner.DisplayResolution
import com.aliothmoon.maafw.runner.MAX_PREVIEW_CONTACTS
import com.aliothmoon.maafw.runner.RemotePreviewPort
import com.aliothmoon.maafw.runner.ResolutionPresets
import com.aliothmoon.maafw.ui.components.PREVIEW_TARGET_FRAME_RATE_HZ
import com.aliothmoon.maafw.ui.components.applyPreviewFrameRateHint
import com.aliothmoon.maafw.ui.pip.PipController
import io.mockk.every
import io.mockk.mockk
import kotlinx.coroutines.ExperimentalCoroutinesApi
import kotlinx.coroutines.flow.MutableStateFlow
import kotlinx.coroutines.test.StandardTestDispatcher
import kotlinx.coroutines.test.TestScope
import kotlinx.coroutines.test.runCurrent
import kotlinx.coroutines.test.runTest
import org.junit.Assert.assertEquals
import org.junit.Assert.assertFalse
import org.junit.Assert.assertNotNull
import org.junit.Assert.assertNull
import org.junit.Assert.assertTrue
import org.junit.Test

@OptIn(ExperimentalCoroutinesApi::class)
class PreviewInteractionPacingRegressionTest {

    private data class ForwardedTouch(
        val action: String,
        val x: Int,
        val y: Int,
        val contact: Int,
    )

    private class RecordingPreviewService(
        private val failOnMove: Boolean = false,
    ) : FakePrivilegedService() {
        val surfaces = mutableListOf<Surface?>()
        val touchCallbacks = mutableListOf<ITouchEventCallback?>()
        val touches = mutableListOf<ForwardedTouch>()
        var latestTouchCallback: ITouchEventCallback? = null
            private set

        override fun setMonitorSurface(surface: Surface?) {
            surfaces += surface
        }

        override fun setTouchCallback(callback: ITouchEventCallback?) {
            latestTouchCallback = callback
            touchCallbacks += callback
        }

        override fun touchDown(x: Int, y: Int, contact: Int) {
            touches += ForwardedTouch("down", x, y, contact)
        }

        override fun touchMove(x: Int, y: Int, contact: Int) {
            if (failOnMove) throw RemoteException("transient binder failure")
            touches += ForwardedTouch("move", x, y, contact)
        }

        override fun touchUp(x: Int, y: Int, contact: Int) {
            touches += ForwardedTouch("up", x, y, contact)
        }
    }

    private fun TestScope.createPort(
        servicePort: FakePrivilegedServicePort,
        touchPreviewEnabled: MutableStateFlow<Boolean> = MutableStateFlow(false),
        onPreviewActiveChanged: (Boolean) -> Unit = {},
    ): RemotePreviewPort = RemotePreviewPort(
        scope = backgroundScope,
        servicePort = servicePort,
        touchPreviewEnabled = touchPreviewEnabled,
        onPreviewActiveChanged = onPreviewActiveChanged,
        ioDispatcher = StandardTestDispatcher(testScheduler),
    ).also { runCurrent() }

    private fun TestScope.reconnectService(
        servicePort: FakePrivilegedServicePort,
        next: FakePrivilegedService,
    ) {
        servicePort.service = null
        servicePort.emit(PrivilegedServiceState.Disconnected)
        runCurrent()
        servicePort.service = next
        servicePort.emit(PrivilegedServiceState.Connected)
        runCurrent()
    }

    @Test
    fun multiTouchForwardingPreservesOrderPositionsAndReleaseWithoutBlockingOnSurface() = runTest {
        val service = RecordingPreviewService()
        val port = createPort(FakePrivilegedServicePort(service))
        val slots = PreviewPointerSlots()
        val viewSize = IntSize(2400, 1080)
        val display = DisplayResolution(1280, 720)

        // Manual touch must forward synchronously even before any preview Surface is attached.
        assertEquals(listOf<Surface?>(null), service.surfaces)

        // Black-bar press outside picture must be rejected on DOWN and never allocate a slot.
        val outsideDown = viewToVirtualDisplay(Offset(120f, 540f), viewSize, display)
        assertFalse(outsideDown.inside)
        assertEquals(-1, slots.indexOf(100L))

        // Three simultaneous fingers inside picture allocate from MAX_PREVIEW_CONTACTS - 1 downwards
        // so low contacts reserved for framework gestures never collide.
        val p1 = viewToVirtualDisplay(Offset(240f, 0f), viewSize, display)
        val p2 = viewToVirtualDisplay(Offset(1200f, 540f), viewSize, display)
        val p3 = viewToVirtualDisplay(Offset(2159f, 1079f), viewSize, display)
        assertTrue(p1.inside && p2.inside && p3.inside)

        val c1 = slots.acquire(1L)
        val c2 = slots.acquire(2L)
        val c3 = slots.acquire(3L)
        assertEquals(MAX_PREVIEW_CONTACTS - 1, c1)
        assertEquals(MAX_PREVIEW_CONTACTS - 2, c2)
        assertEquals(MAX_PREVIEW_CONTACTS - 3, c3)

        slots.remember(c1, p1.offset.x, p1.offset.y)
        port.touchDown(p1.offset.x, p1.offset.y, c1)
        slots.remember(c2, p2.offset.x, p2.offset.y)
        port.touchDown(p2.offset.x, p2.offset.y, c2)
        slots.remember(c3, p3.offset.x, p3.offset.y)
        port.touchDown(p3.offset.x, p3.offset.y, c3)

        // Attach and detach preview surface mid-gesture; touch stream must never stall or reorder.
        port.attachSurface(mockk())
        val p2DragOut = viewToVirtualDisplay(Offset(2400f, 1080f), viewSize, display)
        assertFalse(p2DragOut.inside)
        assertEquals(IntOffset(1279, 719), p2DragOut.offset)
        slots.remember(c2, p2DragOut.offset.x, p2DragOut.offset.y)
        port.touchMove(p2DragOut.offset.x, p2DragOut.offset.y, c2)

        port.detachSurface()
        val p1Move = viewToVirtualDisplay(Offset(540f, 270f), viewSize, display)
        slots.remember(c1, p1Move.offset.x, p1Move.offset.y)
        port.touchMove(p1Move.offset.x, p1Move.offset.y, c1)

        // Release middle finger first, then outer fingers; order and coordinates stay exact.
        val releasedC2 = slots.release(2L)
        assertEquals(c2, releasedC2)
        port.touchUp(p2DragOut.offset.x, p2DragOut.offset.y, releasedC2)

        val releasedC1 = slots.release(1L)
        val releasedC3 = slots.release(3L)
        port.touchUp(p1Move.offset.x, p1Move.offset.y, releasedC1)
        port.touchUp(p3.offset.x, p3.offset.y, releasedC3)

        assertEquals(
            listOf(
                ForwardedTouch("down", p1.offset.x, p1.offset.y, c1),
                ForwardedTouch("down", p2.offset.x, p2.offset.y, c2),
                ForwardedTouch("down", p3.offset.x, p3.offset.y, c3),
                ForwardedTouch("move", 1279, 719, c2),
                ForwardedTouch("move", p1Move.offset.x, p1Move.offset.y, c1),
                ForwardedTouch("up", 1279, 719, c2),
                ForwardedTouch("up", p1Move.offset.x, p1Move.offset.y, c1),
                ForwardedTouch("up", p3.offset.x, p3.offset.y, c3),
            ),
            service.touches,
        )
        assertEquals(-1, slots.indexOf(1L))
        assertEquals(-1, slots.indexOf(2L))
        assertEquals(-1, slots.indexOf(3L))
    }

    @Test
    fun exitCleanupReleasesEveryHeldPointerAtLastClampedPositionWithoutStuckSlots() = runTest {
        val service = RecordingPreviewService()
        val port = createPort(FakePrivilegedServicePort(service))
        val slots = PreviewPointerSlots()
        val viewSize = IntSize(2400, 1080)
        val display = DisplayResolution(1920, 1080)

        val c1 = slots.acquire(11L)
        val c2 = slots.acquire(22L)
        val c3 = slots.acquire(33L)

        val clampRight = viewToVirtualDisplay(Offset(2500f, 540f), viewSize, display)
        assertFalse(clampRight.inside)
        assertEquals(IntOffset(1919, 540), clampRight.offset)

        slots.remember(c1, 100, 200)
        slots.remember(c2, clampRight.offset.x, clampRight.offset.y)
        slots.remember(c3, 640, 360)

        // Finger 3 releases normally before fullscreen exit.
        assertEquals(c3, slots.release(33L))

        // Exit cleanup emits individual UP events only for still-held contacts (no global CANCEL).
        slots.releaseHeld { contact, x, y -> port.touchUp(x, y, contact) }

        assertEquals(2, service.touches.size)
        assertTrue(service.touches.all { it.action == "up" })
        assertEquals(
            setOf(
                ForwardedTouch("up", 100, 200, c1),
                ForwardedTouch("up", 1919, 540, c2),
            ),
            service.touches.toSet(),
        )
        assertEquals(-1, slots.indexOf(11L))
        assertEquals(-1, slots.indexOf(22L))
        assertEquals(-1, slots.indexOf(33L))

        // Second cleanup is a no-op with zero residual held contacts.
        slots.releaseHeld { contact, x, y -> port.touchUp(x, y, contact) }
        assertEquals(2, service.touches.size)
    }

    @Test
    fun touchPreviewOverlayToggleAndSurfaceDetachCleanUpCallbacksAndMarkersWithoutBlockingTouch() =
        runTest {
            val service = RecordingPreviewService()
            val touchOverlayEnabled = MutableStateFlow(true)
            val activeEvents = mutableListOf<Boolean>()
            val port = createPort(
                servicePort = FakePrivilegedServicePort(service),
                touchPreviewEnabled = touchOverlayEnabled,
                onPreviewActiveChanged = { activeEvents += it },
            )

            val surface = mockk<Surface>()
            port.attachSurface(surface)
            assertEquals(listOf(true), activeEvents)
            val registeredCallback = service.latestTouchCallback
            assertNotNull(registeredCallback)

            // Simulated task touch overlay callbacks populate markers without affecting manual touch.
            registeredCallback!!.onCallback(300, 400, MotionEvent.ACTION_POINTER_DOWN, 0)
            registeredCallback.onCallback(320, 410, MotionEvent.ACTION_MOVE, 0)
            registeredCallback.onCallback(320, 410, MotionEvent.ACTION_POINTER_UP, 0)
            assertEquals(3, port.markers.value.size)
            assertEquals(MotionEvent.ACTION_DOWN, port.markers.value[0].action)
            assertEquals(MotionEvent.ACTION_MOVE, port.markers.value[1].action)
            assertEquals(MotionEvent.ACTION_UP, port.markers.value[2].action)

            // Disabling touch preview clears markers and unregisters callback WITHOUT re-sending Surface.
            val surfaceCountBeforeToggle = service.surfaces.size
            touchOverlayEnabled.value = false
            runCurrent()
            assertEquals(surfaceCountBeforeToggle, service.surfaces.size)
            assertNull(service.latestTouchCallback)
            assertTrue(port.markers.value.isEmpty())

            // Manual input still forwards directly while touch preview overlay is off.
            port.touchDown(500, 300, MAX_PREVIEW_CONTACTS - 1)
            port.touchUp(500, 300, MAX_PREVIEW_CONTACTS - 1)
            assertEquals(2, service.touches.size)

            // Re-enabling overlay registers callback again; detaching surface clears everything cleanly.
            touchOverlayEnabled.value = true
            runCurrent()
            assertNotNull(service.latestTouchCallback)
            service.latestTouchCallback!!.onCallback(100, 100, MotionEvent.ACTION_DOWN, 0)
            assertEquals(1, port.markers.value.size)

            port.detachSurface()
            assertNull(service.latestTouchCallback)
            assertTrue(port.markers.value.isEmpty())
            assertEquals(listOf(true, false), activeEvents)
        }

    @Test
    fun manualTouchDegradesSafelyOnRemoteExceptionWithoutBlockingSubsequentRelease() = runTest {
        val flakyService = RecordingPreviewService(failOnMove = true)
        val port = createPort(FakePrivilegedServicePort(flakyService))
        val contact = MAX_PREVIEW_CONTACTS - 1

        port.touchDown(100, 200, contact)
        // RemoteException on touchMove must be absorbed without throwing or dropping touchUp.
        port.touchMove(150, 220, contact)
        port.touchUp(150, 220, contact)

        assertEquals(
            listOf(
                ForwardedTouch("down", 100, 200, contact),
                ForwardedTouch("up", 150, 220, contact),
            ),
            flakyService.touches,
        )
    }

    @Test
    fun multiGenerationReconnectBumpsSurfaceEpochPreventsStaleHandoffAndRoutesTouch() = runTest {
        val gen1 = RecordingPreviewService()
        val gen2 = RecordingPreviewService()
        val gen3 = RecordingPreviewService()
        val servicePort = FakePrivilegedServicePort(gen1)
        val activeEvents = mutableListOf<Boolean>()
        val port = createPort(
            servicePort = servicePort,
            onPreviewActiveChanged = { activeEvents += it },
        )

        val surface1 = mockk<Surface>()
        val surface2 = mockk<Surface>()
        val surface3 = mockk<Surface>()

        port.attachSurface(surface1)
        port.touchDown(10, 20, MAX_PREVIEW_CONTACTS - 1)
        assertEquals(0, port.surfaceEpoch.value)
        assertEquals(listOf(true), activeEvents)

        // Generation 1 -> 2: old surface must NOT be handed to gen2; surfaceEpoch increments to 1.
        reconnectService(servicePort, gen2)
        assertEquals(emptyList<Surface?>(), gen2.surfaces)
        assertEquals(1, port.surfaceEpoch.value)
        assertEquals(listOf(true, false), activeEvents)

        // UI rebuilds SurfaceView for epoch 1: detach old, attach replacement to gen2.
        port.detachSurface()
        port.attachSurface(surface2)
        assertEquals(listOf<Surface?>(null, surface2), gen2.surfaces)
        assertEquals(listOf(true, false, true), activeEvents)

        // Generation 2 -> 3: disconnect gap drops touches safely without throwing.
        servicePort.service = null
        servicePort.emit(PrivilegedServiceState.Disconnected)
        runCurrent()
        port.touchMove(30, 40, MAX_PREVIEW_CONTACTS - 1)
        assertEquals(listOf(true, false, true, false), activeEvents)

        servicePort.service = gen3
        servicePort.emit(PrivilegedServiceState.Connected)
        runCurrent()
        assertEquals(emptyList<Surface?>(), gen3.surfaces)
        assertEquals(2, port.surfaceEpoch.value)

        port.detachSurface()
        port.attachSurface(surface3)
        port.touchUp(50, 60, MAX_PREVIEW_CONTACTS - 1)

        assertEquals(listOf<Surface?>(null, surface3), gen3.surfaces)
        assertEquals(listOf(true, false, true, false, true), activeEvents)
        assertEquals(listOf(ForwardedTouch("down", 10, 20, MAX_PREVIEW_CONTACTS - 1)), gen1.touches)
        assertEquals(emptyList<ForwardedTouch>(), gen2.touches)
        assertEquals(listOf(ForwardedTouch("up", 50, 60, MAX_PREVIEW_CONTACTS - 1)), gen3.touches)
    }

    @Test
    fun pipAspectRatioClampingAndFrameRateHintStaySafeAcrossResolutionsAndConcurrentRelease() {
        // Built-in 720P and 1080P presets and extreme dimensions stay within Android PiP bounds.
        val cases = ResolutionPresets.builtIn.map { it.resolution.width to it.resolution.height } +
            listOf(
                3840 to 720,
                720 to 3840,
                239 to 100,
                100 to 239,
                0 to 0,
                -1280 to 720,
            )
        for ((w, h) in cases) {
            val clamped = PipController.clampAspectRatio(w, h)
            val ratio = clamped.numerator.toFloat() / clamped.denominator
            assertTrue("numerator must be positive for ${w}x$h", clamped.numerator > 0)
            assertTrue("denominator must be positive for ${w}x$h", clamped.denominator > 0)
            assertTrue(
                "ratio $ratio out of bounds for ${w}x$h",
                ratio in PipController.MIN_RATIO..PipController.MAX_RATIO,
            )
        }

        // Frame-rate hint respects API floor, Surface validity, and concurrent PiP/fullscreen release.
        val validSurface = mockk<Surface>()
        every { validSurface.isValid } returns true
        val releasedSurface = mockk<Surface>()
        every { releasedSurface.isValid } returns false

        var hintCalls = 0
        assertFalse(
            applyPreviewFrameRateHint(
                surface = validSurface,
                sdkInt = Build.VERSION_CODES.Q,
                applyHint = { _, _ -> hintCalls++ },
            ),
        )
        assertFalse(
            applyPreviewFrameRateHint(
                surface = releasedSurface,
                sdkInt = Build.VERSION_CODES.UPSIDE_DOWN_CAKE,
                applyHint = { _, _ -> hintCalls++ },
            ),
        )
        assertTrue(
            applyPreviewFrameRateHint(
                surface = validSurface,
                sdkInt = Build.VERSION_CODES.R,
                applyHint = { _, _ -> hintCalls++ },
            ),
        )
        assertFalse(
            applyPreviewFrameRateHint(
                surface = validSurface,
                sdkInt = Build.VERSION_CODES.UPSIDE_DOWN_CAKE,
                applyHint = { _, _ -> throw IllegalStateException("surface detached during PiP transition") },
            ),
        )
        assertEquals(1, hintCalls)
        assertEquals(60f, PREVIEW_TARGET_FRAME_RATE_HZ, 0.001f)
    }

    @Test
    fun previewBadgeAndPrimaryMigrationGuardFollowRunningAndWatchdogTransitions() {
        // Active background task never allows primary-display migration and surfaces fault states.
        assertFalse(
            canShowMigrateToPrimaryButton(
                backend = RemoteBackend.SHIZUKU,
                privilegedConnected = true,
                running = true,
                watchdogState = WatchdogState.READY,
            ),
        )
        assertEquals(
            PreviewBadgeStatus.RUNNING,
            resolvePreviewBadgeStatus(WatchdogState.READY, running = true),
        )
        assertEquals(
            PreviewBadgeStatus.APP_STOPPED,
            resolvePreviewBadgeStatus(WatchdogState.APP_DIED, running = true),
        )
        assertEquals(
            PreviewBadgeStatus.DISPLAY_DRIFT,
            resolvePreviewBadgeStatus(WatchdogState.DISPLAY_DRIFT, running = true),
        )

        // Idle privileged session allows migration only when watchdog confirms READY.
        assertTrue(
            canShowMigrateToPrimaryButton(
                backend = RemoteBackend.ROOT,
                privilegedConnected = true,
                running = false,
                watchdogState = WatchdogState.READY,
            ),
        )
        assertFalse(
            canShowMigrateToPrimaryButton(
                backend = RemoteBackend.ACCESSIBILITY,
                privilegedConnected = true,
                running = false,
                watchdogState = WatchdogState.READY,
            ),
        )
        assertEquals(
            PreviewBadgeStatus.READY,
            resolvePreviewBadgeStatus(WatchdogState.READY, running = false),
        )
        assertEquals(
            PreviewBadgeStatus.IDLE,
            resolvePreviewBadgeStatus(WatchdogState.WATCHING, running = false),
        )
    }

    @Test
    fun touchCoordinateMappingClampsLetterboxAndPillarboxFor720PAnd1080P() {
        val portraitView = IntSize(1080, 2400)
        val res720 = DisplayResolution(1280, 720)
        // Letterboxed 16:9 inside 1080x2400: scale = 1080/1280 = 0.84375, height = 607.5, offsetY = 896.25.
        val topBlackBar = viewToVirtualDisplay(Offset(540f, 895f), portraitView, res720)
        assertFalse(topBlackBar.inside)
        assertEquals(0, topBlackBar.offset.y)

        val insideCenter = viewToVirtualDisplay(Offset(540f, 1200f), portraitView, res720)
        assertTrue(insideCenter.inside)
        assertEquals(IntOffset(640, 360), insideCenter.offset)

        val res1080 = DisplayResolution(1920, 1080)
        val ultrawideView = IntSize(2600, 1080)
        // Pillarboxed 1080p inside 2600x1080: scale = 1.0, offsetX = 340.
        val leftBar = viewToVirtualDisplay(Offset(339.5f, 540f), ultrawideView, res1080)
        assertFalse(leftBar.inside)
        assertEquals(IntOffset(0, 540), leftBar.offset)

        val rightDrag = viewToVirtualDisplay(Offset(2599f, 1079f), ultrawideView, res1080)
        assertFalse(rightDrag.inside)
        assertEquals(IntOffset(1919, 1079), rightDrag.offset)
    }
}
