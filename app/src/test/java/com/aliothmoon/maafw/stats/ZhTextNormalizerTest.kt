package com.aliothmoon.maafw.stats

import org.junit.Assert.assertEquals
import org.junit.Test

class ZhTextNormalizerTest {
    @Test
    fun `toSimplified folds traditional characters matching cpp table`() {
        assertEquals("银鲳", ZhTextNormalizer.toSimplified("銀鯧"))
        assertEquals("缤纷园艺", ZhTextNormalizer.toSimplified("繽紛園藝"))
        assertEquals("背包已满", ZhTextNormalizer.toSimplified("背包已滿"))
    }

    @Test
    fun `normalizeZhOcr maps Taiwan UI regional terms`() {
        assertEquals("奇物商城", ZhTextNormalizer.normalizeZhOcr("奇物百貨"))
        assertEquals("联机生机值已耗尽", ZhTextNormalizer.normalizeZhOcr("連線生機值已耗盡"))
        assertEquals("点击屏幕继续", ZhTextNormalizer.normalizeZhOcr("點擊畫面繼續"))
        assertEquals("与服务器断开", ZhTextNormalizer.normalizeZhOcr("與伺服器中斷連線"))
    }

    @Test
    fun `normalizeRecipeName maps regional crop and recipe aliases`() {
        assertEquals("土豆", ZhTextNormalizer.normalizeRecipeName("馬鈴薯"))
        assertEquals("菠萝", ZhTextNormalizer.normalizeRecipeName("鳳梨"))
        assertEquals("卷心菜", ZhTextNormalizer.normalizeRecipeName("高麗菜"))
    }

    @Test
    fun `harvestCatalog normalizeLookupText supports zh-TW names and quantities`() {
        assertEquals("银鲳", HarvestCatalog.normalizeLookupText("銀鯧 ×2"))
        assertEquals("土豆", HarvestCatalog.normalizeLookupText("獲得了馬鈴薯 x1"))
    }
}
