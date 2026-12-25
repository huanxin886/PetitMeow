package com.aliothmoon.maafw.remote.internal

import android.graphics.PixelFormat
import android.hardware.HardwareBuffer
import android.hardware.display.VirtualDisplay
import android.media.ImageReader
import android.os.Build
import android.view.Surface
import androidx.annotation.VisibleForTesting
import com.aliothmoon.maafw.bridge.NativeBridgeLib
import com.aliothmoon.maafw.third.Ln

/**
 * 复用虚拟屏出帧活性探针：静止界面本来就不出帧，单看帧计数分不出屏坏没坏，
 * 所以先短时被动观察，无新帧时把输出 Surface 暂换至临时 ImageReader 再换回，逼系统合成一帧。
 */
internal object DisplayFrameProbe {
    private const val TAG = "DisplayFrameProbe"
    private const val SPARE_MAX_IMAGES = 3
    private const val PASSIVE_WAIT_MS = 100L

    /** 换走与换回挨着会被 SurfaceFlinger 合并成没换过，逼不出重合成 */
    private const val DETACH_MS = 50L
    private const val FRAME_TIMEOUT_MS = 1_000L
    private const val POLL_MS = 10L
    private const val ATTEMPTS = 2

    fun stillComposes(display: VirtualDisplay, output: Surface, width: Int, height: Int): Boolean {
        if (width <= 0 || height <= 0) return false
        if (!NativeBridgeLib.LOADED) return true
        val spare = runCatching { newSpareImageReader(width, height) }
            .getOrElse {
                Ln.w("$TAG: spare surface unavailable, assume the display is alive", it)
                return true
            }
        return try {
            probe(
                frameCount = NativeBridgeLib::getFrameCount,
                detach = { display.surface = spare.surface },
                attach = { display.surface = output },
                sleepMs = Thread::sleep,
            )
        } catch (e: InterruptedException) {
            Thread.currentThread().interrupt()
            Ln.w("$TAG: surface swap interrupted", e)
            false
        } catch (e: Exception) {
            Ln.w("$TAG: surface swap failed", e)
            false
        } finally {
            runCatching { spare.close() }
                .onFailure { Ln.w("$TAG: close spare ImageReader failed: ${it.message}") }
        }
    }

    private fun newSpareImageReader(width: Int, height: Int): ImageReader =
        if (Build.VERSION.SDK_INT >= Build.VERSION_CODES.Q) {
            ImageReader.newInstance(
                width,
                height,
                PixelFormat.RGBA_8888,
                SPARE_MAX_IMAGES,
                HardwareBuffer.USAGE_CPU_READ_OFTEN or HardwareBuffer.USAGE_GPU_SAMPLED_IMAGE,
            )
        } else {
            ImageReader.newInstance(
                width,
                height,
                PixelFormat.RGBA_8888,
                SPARE_MAX_IMAGES,
            )
        }

    @VisibleForTesting
    internal fun probe(
        frameCount: () -> Long,
        detach: () -> Unit,
        attach: () -> Unit,
        sleepMs: (Long) -> Unit,
    ): Boolean {
        val baseline = frameCount()
        fun frameWithin(timeoutMs: Long): Boolean {
            repeat((timeoutMs / POLL_MS).toInt()) {
                if (frameCount() != baseline) return true
                sleepMs(POLL_MS)
            }
            return frameCount() != baseline
        }

        if (frameWithin(PASSIVE_WAIT_MS)) return true
        repeat(ATTEMPTS) {
            try {
                detach()
                sleepMs(DETACH_MS)
            } finally {
                attach()
            }
            if (frameWithin(FRAME_TIMEOUT_MS)) return true
        }
        return false
    }
}
