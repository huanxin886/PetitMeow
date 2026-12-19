package com.aliothmoon.maafw.ui.tasks

import androidx.compose.ui.unit.IntOffset
import androidx.compose.ui.unit.IntSize
import org.junit.Assert.assertEquals
import org.junit.Test

class PreviewKeyboardButtonTest {

    @Test
    fun `default anchor places button at right middle`() {
        val offset = resolvePreviewKeyboardButtonOffset(
            anchor = PreviewKeyboardButtonAnchor(),
            containerSize = IntSize(width = 1000, height = 500),
            buttonSizePx = 100,
            edgeMarginPx = 20,
            verticalMarginPx = 30,
        )
        assertEquals(IntOffset(x = 880, y = 200), offset)
    }

    @Test
    fun `snap to edge chooses left or right based on horizontal midpoint`() {
        val container = IntSize(width = 1000, height = 500)

        val snappedLeft = snapPreviewKeyboardButtonToEdge(
            currentLeftPx = 400f, // center = 450 < 500
            currentTopPx = 30f,
            containerSize = container,
            buttonSizePx = 100,
            verticalMarginPx = 30,
        )
        assertEquals(PreviewButtonHorizontalEdge.LEFT, snappedLeft.edge)
        assertEquals(0f, snappedLeft.yFraction, 1e-4f)

        val snappedRight = snapPreviewKeyboardButtonToEdge(
            currentLeftPx = 460f, // center = 510 >= 500
            currentTopPx = 370f,
            containerSize = container,
            buttonSizePx = 100,
            verticalMarginPx = 30,
        )
        assertEquals(PreviewButtonHorizontalEdge.RIGHT, snappedRight.edge)
        assertEquals(1f, snappedRight.yFraction, 1e-4f)
    }

    @Test
    fun `anchor encode and decode round trip and sanitize invalid input`() {
        val left = PreviewKeyboardButtonAnchor(PreviewButtonHorizontalEdge.LEFT, 0.25f)
        assertEquals(left, decodePreviewKeyboardButtonAnchor(encodePreviewKeyboardButtonAnchor(left)))

        val clamped = decodePreviewKeyboardButtonAnchor("right:2.5")
        assertEquals(PreviewButtonHorizontalEdge.RIGHT, clamped.edge)
        assertEquals(1f, clamped.yFraction, 1e-4f)

        assertEquals(PreviewKeyboardButtonAnchor(), decodePreviewKeyboardButtonAnchor(null))
        assertEquals(PreviewKeyboardButtonAnchor(), decodePreviewKeyboardButtonAnchor("invalid"))
        assertEquals(PreviewKeyboardButtonAnchor(), decodePreviewKeyboardButtonAnchor("center:0.5"))
        assertEquals(PreviewKeyboardButtonAnchor(), decodePreviewKeyboardButtonAnchor("left:NaN"))
    }
}
