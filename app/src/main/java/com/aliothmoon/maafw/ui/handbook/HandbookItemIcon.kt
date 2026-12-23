package com.aliothmoon.maafw.ui.handbook

import androidx.compose.foundation.Image
import androidx.compose.foundation.layout.Box
import androidx.compose.foundation.layout.size
import androidx.compose.runtime.Composable
import androidx.compose.runtime.LaunchedEffect
import androidx.compose.runtime.getValue
import androidx.compose.runtime.mutableStateOf
import androidx.compose.runtime.produceState
import androidx.compose.runtime.remember
import androidx.compose.runtime.setValue
import androidx.compose.ui.Alignment
import androidx.compose.ui.Modifier
import androidx.compose.ui.graphics.ColorFilter
import androidx.compose.ui.graphics.ColorMatrix
import androidx.compose.ui.layout.ContentScale
import androidx.compose.ui.platform.LocalContext
import androidx.compose.ui.platform.LocalInspectionMode
import androidx.compose.ui.unit.Dp
import kotlinx.coroutines.Dispatchers
import kotlinx.coroutines.withContext

private const val LOCKED_ICON_ALPHA: Float = 0.48f

@Composable
private fun rememberHandbookIconCatalog(): HandbookIconCatalog? {
    HandbookIconCatalog.cachedOrNull()?.let { return it }
    val context = LocalContext.current
    val appContext = remember(context) { context.applicationContext ?: context }
    val loaded by produceState<HandbookIconCatalog?>(
        initialValue = HandbookIconCatalog.cachedOrNull(),
        key1 = appContext,
    ) {
        if (value == null) {
            value = withContext(Dispatchers.IO) {
                HandbookIconCatalog.fromAssets(appContext)
            }
        }
    }
    return loaded
}

/**
 * 统一图鉴图标 Compose 组件（生物、菜谱、食材与物品通用）。
 *
 * 按需从 [HandbookIconCache] 异步加载并缓存图标；未收录、加载中或离线失败时平滑渲染 [fallback]，
 * 当 [locked] 为 `true` 时自动应用去饱和灰度与半透明样式。
 */
@Composable
fun HandbookItemIcon(
    itemName: String,
    size: Dp,
    modifier: Modifier = Modifier,
    locked: Boolean = false,
    contentDescription: String? = null,
    fallback: @Composable () -> Unit,
) {
    if (LocalInspectionMode.current) {
        HandbookFallbackContainer(size = size, modifier = modifier, fallback = fallback)
        return
    }
    val catalog = rememberHandbookIconCatalog()
    val spec = remember(itemName, catalog) { catalog?.resolveIconSpec(itemName) }
    HandbookResolvedIcon(
        spec = spec,
        size = size,
        modifier = modifier,
        locked = locked,
        contentDescription = contentDescription,
        fallback = fallback,
    )
}

/**
 * 花卉专用图鉴图标组件，自动适配花系与花色跨表别名规则（含紫罗兰、大花马齿苋、香槟雏菊等）。
 */
@Composable
fun HandbookFlowerIcon(
    familyId: String,
    familyNameZh: String,
    colorId: String,
    colorNameZh: String,
    size: Dp,
    modifier: Modifier = Modifier,
    locked: Boolean = false,
    contentDescription: String? = null,
    fallback: @Composable () -> Unit,
) {
    if (LocalInspectionMode.current) {
        HandbookFallbackContainer(size = size, modifier = modifier, fallback = fallback)
        return
    }
    val catalog = rememberHandbookIconCatalog()
    val spec = remember(familyId, familyNameZh, colorId, colorNameZh, catalog) {
        catalog?.resolveFlowerIconSpec(
            familyId = familyId,
            familyNameZh = familyNameZh,
            colorId = colorId,
            colorNameZh = colorNameZh,
        )
    }
    HandbookResolvedIcon(
        spec = spec,
        size = size,
        modifier = modifier,
        locked = locked,
        contentDescription = contentDescription,
        fallback = fallback,
    )
}

@Composable
private fun HandbookResolvedIcon(
    spec: HandbookIconSpec?,
    size: Dp,
    modifier: Modifier,
    locked: Boolean,
    contentDescription: String?,
    fallback: @Composable () -> Unit,
) {
    if (spec == null) {
        HandbookFallbackContainer(size = size, modifier = modifier, fallback = fallback)
        return
    }

    val context = LocalContext.current
    val cache = remember(context) { HandbookIconCache.getInstance(context) }
    var imageBitmap by remember(spec.cacheKey, cache) {
        mutableStateOf(cache.getFromMemory(spec))
    }

    LaunchedEffect(spec.cacheKey, cache) {
        if (imageBitmap == null) {
            imageBitmap = cache.load(spec)
        }
    }

    val loaded = imageBitmap
    if (loaded == null) {
        HandbookFallbackContainer(size = size, modifier = modifier, fallback = fallback)
        return
    }

    val colorFilter = remember(locked) {
        if (locked) {
            ColorFilter.colorMatrix(ColorMatrix().apply { setToSaturation(0f) })
        } else {
            null
        }
    }
    Image(
        bitmap = loaded,
        contentDescription = contentDescription,
        modifier = modifier.size(size),
        contentScale = ContentScale.Fit,
        alpha = if (locked) LOCKED_ICON_ALPHA else 1f,
        colorFilter = colorFilter,
    )
}

@Composable
private fun HandbookFallbackContainer(
    size: Dp,
    modifier: Modifier,
    fallback: @Composable () -> Unit,
) {
    Box(
        modifier = modifier.size(size),
        contentAlignment = Alignment.Center,
    ) {
        fallback()
    }
}
