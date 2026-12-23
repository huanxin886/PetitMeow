package com.aliothmoon.maafw.ui.settings

import android.graphics.Bitmap
import android.graphics.BitmapFactory
import androidx.compose.foundation.Image
import androidx.compose.foundation.layout.Arrangement
import androidx.compose.foundation.layout.Box
import androidx.compose.foundation.layout.Column
import androidx.compose.foundation.layout.Row
import androidx.compose.foundation.layout.fillMaxSize
import androidx.compose.foundation.layout.fillMaxWidth
import androidx.compose.foundation.layout.padding
import androidx.compose.foundation.layout.size
import androidx.compose.foundation.shape.RoundedCornerShape
import androidx.compose.material3.MaterialTheme
import androidx.compose.material3.Text
import androidx.compose.runtime.Composable
import androidx.compose.runtime.LaunchedEffect
import androidx.compose.runtime.collectAsState
import androidx.compose.runtime.getValue
import androidx.compose.runtime.mutableIntStateOf
import androidx.compose.runtime.mutableStateOf
import androidx.compose.runtime.remember
import androidx.compose.runtime.setValue
import androidx.compose.ui.Alignment
import androidx.compose.ui.Modifier
import androidx.compose.ui.draw.clip
import androidx.compose.ui.draw.shadow
import androidx.compose.ui.graphics.ImageBitmap
import androidx.compose.ui.graphics.asImageBitmap
import androidx.compose.ui.layout.ContentScale
import androidx.compose.ui.layout.onSizeChanged
import androidx.compose.ui.platform.LocalContext
import androidx.compose.ui.platform.LocalDensity
import androidx.compose.ui.text.font.FontWeight
import androidx.compose.ui.unit.dp
import androidx.core.graphics.drawable.toBitmap
import com.aliothmoon.maafw.MaaDispatchers
import com.aliothmoon.maafw.constant.AppFiles
import com.aliothmoon.maafw.constant.AppPaths
import com.aliothmoon.maafw.project.PiUnpackGeneration
import com.aliothmoon.maafw.theme.MaaDesignTokens
import com.aliothmoon.maafw.theme.MaaTheme
import com.aliothmoon.maafw.ui.components.MaaMarkdown
import kotlinx.coroutines.withContext
import timber.log.Timber
import java.io.File
import kotlin.math.max

private val AboutIconMinSize = 56.dp
private val AboutIconDefaultSize = 72.dp
private val AboutIconMaxSize = 104.dp

/**
 * 关于卡顶部的项目名片：左侧严格 1:1 等比缩放图标（与右侧标题+简介上下对齐，钳位在 56..104dp）+ 右侧名称与简介。
 *
 * 图标优先从 PI 解包目录按最大目标尺寸解码以避免模糊或被固定尺寸裁剪，缺失时回落应用图标。
 */
@Composable
internal fun AboutHeader(
    name: String,
    icon: String?,
    description: String?,
    modifier: Modifier = Modifier,
) {
    val context = LocalContext.current
    val iconShape = RoundedCornerShape(MaaTheme.style.radii.large)
    val density = LocalDensity.current
    val maxIconPx = with(density) { AboutIconMaxSize.roundToPx() }
    val generation by PiUnpackGeneration.value.collectAsState()
    var textBlockHeightPx by remember { mutableIntStateOf(0) }
    val iconSide = if (textBlockHeightPx > 0) {
        with(density) { textBlockHeightPx.toDp() }.coerceIn(AboutIconMinSize, AboutIconMaxSize)
    } else {
        AboutIconDefaultSize
    }

    val fallbackBitmap = remember(context) {
        context.applicationInfo.loadIcon(context.packageManager).toBitmap().asImageBitmap()
    }
    var piBitmap by remember(icon, generation) { mutableStateOf<ImageBitmap?>(null) }
    LaunchedEffect(icon, maxIconPx, generation) {
        piBitmap = if (icon.isNullOrBlank()) {
            null
        } else {
            loadAboutIconBitmap(icon, maxIconPx)
        }
    }

    Row(
        modifier = modifier
            .fillMaxWidth()
            .padding(vertical = MaaDesignTokens.Spacing.md),
        verticalAlignment = Alignment.CenterVertically,
        horizontalArrangement = Arrangement.spacedBy(MaaDesignTokens.Spacing.lg),
    ) {
        // 按右侧标题+简介实测高度计算 1:1 正方形边长（钳位在 56..104dp），
        // 既避免大尺寸位图在 IntrinsicSize.Min 下把行高强行顶到上限，又严格保持原图比例不拉伸变形。
        Box(
            modifier = Modifier
                .size(iconSide)
                .shadow(MaaTheme.style.cardElevation, iconShape)
                .clip(iconShape),
            contentAlignment = Alignment.Center,
        ) {
            Image(
                bitmap = piBitmap ?: fallbackBitmap,
                contentDescription = name,
                contentScale = ContentScale.Crop,
                modifier = Modifier.fillMaxSize(),
            )
        }
        Column(
            modifier = Modifier
                .weight(1f)
                .onSizeChanged { textBlockHeightPx = it.height },
            verticalArrangement = Arrangement.spacedBy(MaaDesignTokens.Spacing.xs),
        ) {
            Text(
                text = name,
                style = MaterialTheme.typography.titleMedium,
                fontWeight = FontWeight.SemiBold,
                color = MaterialTheme.colorScheme.onSurface,
            )
            description?.takeIf(String::isNotBlank)?.let {
                MaaMarkdown(
                    text = it,
                    style = MaterialTheme.typography.bodySmall,
                    color = MaterialTheme.colorScheme.onSurfaceVariant,
                )
            }
        }
    }
}

private suspend fun loadAboutIconBitmap(path: String, targetPx: Int): ImageBitmap? =
    withContext(MaaDispatchers.IO) {
        val file = File(AppPaths.ROOT, "${AppFiles.PI_DIR}/$path")
        if (!file.isFile || !file.canRead()) return@withContext null
        runCatching {
            val bounds = BitmapFactory.Options().apply { inJustDecodeBounds = true }
            file.inputStream().use { BitmapFactory.decodeStream(it, null, bounds) }
            val options = BitmapFactory.Options().apply {
                inSampleSize = computeIconSampleSize(bounds.outWidth, bounds.outHeight, targetPx)
                inPreferredConfig = Bitmap.Config.ARGB_8888
            }
            file.inputStream().use { BitmapFactory.decodeStream(it, null, options) }
                ?.asImageBitmap()
        }.onFailure {
            Timber.w("About header PI icon unavailable: %s (%s)", file.path, it.message)
        }.getOrNull()
    }

private fun computeIconSampleSize(width: Int, height: Int, targetPx: Int): Int {
    if (width <= 0 || height <= 0 || targetPx <= 0) return 1
    var sample = 1
    var shortSide = max(1, minOf(width, height))
    while (shortSide / 2 >= targetPx) {
        shortSide /= 2
        sample *= 2
    }
    return sample
}
