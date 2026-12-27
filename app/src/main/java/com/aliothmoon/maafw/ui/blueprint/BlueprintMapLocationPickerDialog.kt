package com.aliothmoon.maafw.ui.blueprint

import android.graphics.BitmapFactory
import androidx.compose.foundation.BorderStroke
import androidx.compose.foundation.Canvas
import androidx.compose.foundation.Image
import androidx.compose.foundation.background
import androidx.compose.foundation.border
import androidx.compose.foundation.gestures.detectTapGestures
import androidx.compose.foundation.layout.Arrangement
import androidx.compose.foundation.layout.Box
import androidx.compose.foundation.layout.BoxWithConstraints
import androidx.compose.foundation.layout.Column
import androidx.compose.foundation.layout.Row
import androidx.compose.foundation.layout.Spacer
import androidx.compose.foundation.layout.aspectRatio
import androidx.compose.foundation.layout.fillMaxHeight
import androidx.compose.foundation.layout.fillMaxSize
import androidx.compose.foundation.layout.fillMaxWidth
import androidx.compose.foundation.layout.height
import androidx.compose.foundation.layout.heightIn
import androidx.compose.foundation.layout.padding
import androidx.compose.foundation.layout.width
import androidx.compose.foundation.shape.RoundedCornerShape
import androidx.compose.foundation.text.KeyboardOptions
import androidx.compose.material3.CircularProgressIndicator
import androidx.compose.material3.MaterialTheme
import androidx.compose.material3.OutlinedTextField
import androidx.compose.material3.Surface
import androidx.compose.material3.Text
import androidx.compose.material3.TextButton
import androidx.compose.runtime.Composable
import androidx.compose.runtime.LaunchedEffect
import androidx.compose.runtime.getValue
import androidx.compose.runtime.mutableIntStateOf
import androidx.compose.runtime.mutableStateOf
import androidx.compose.runtime.remember
import androidx.compose.runtime.setValue
import androidx.compose.ui.Alignment
import androidx.compose.ui.Modifier
import androidx.compose.ui.draw.clip
import androidx.compose.ui.geometry.Offset
import androidx.compose.ui.geometry.Size
import androidx.compose.ui.graphics.Color
import androidx.compose.ui.graphics.ImageBitmap
import androidx.compose.ui.graphics.asImageBitmap
import androidx.compose.ui.graphics.drawscope.Stroke
import androidx.compose.ui.input.pointer.pointerInput
import androidx.compose.ui.layout.ContentScale
import androidx.compose.ui.res.stringResource
import androidx.compose.ui.text.font.FontWeight
import androidx.compose.ui.text.input.KeyboardType
import androidx.compose.ui.unit.dp
import androidx.compose.ui.window.Dialog
import androidx.compose.ui.window.DialogProperties
import com.aliothmoon.maafw.MaaDispatchers
import com.aliothmoon.maafw.R
import com.aliothmoon.maafw.ui.components.MaaButton
import kotlinx.coroutines.withContext
import kotlinx.serialization.json.Json
import kotlinx.serialization.json.JsonObject
import kotlinx.serialization.json.JsonPrimitive
import kotlinx.serialization.json.intOrNull
import java.io.File
import kotlin.math.floor

private data class CachedIslandMapPreview(
    val islandId: String,
    val cols: Int,
    val rows: Int,
    val gxMin: Int,
    val gzMin: Int,
    val bitmap: ImageBitmap,
)

private val mapMetaJson = Json { ignoreUnknownKeys = true; isLenient = true }

private fun loadFirstCachedIslandPreview(piRoot: File?): CachedIslandMapPreview? {
    if (piRoot == null) return null
    val islandsDir = File(piRoot, "cache/islands")
    val dirs = islandsDir.listFiles()?.filter { it.isDirectory }?.sortedByDescending { it.lastModified() }
        ?: return null
    for (dir in dirs) {
        val panoFile = File(dir, "pano_rect.png")
        if (!panoFile.isFile) continue
        var cols = 208
        var rows = 144
        var gxMin = 320
        var gzMin = 128
        val bppFile = File(dir, "bpp_terrain.json")
        if (bppFile.isFile) {
            runCatching {
                val obj = mapMetaJson.parseToJsonElement(bppFile.readText(Charsets.UTF_8)) as? JsonObject
                if (obj != null) {
                    (obj["cols"] as? JsonPrimitive)?.intOrNull?.takeIf { it > 0 }?.let { cols = it }
                    (obj["rows"] as? JsonPrimitive)?.intOrNull?.takeIf { it > 0 }?.let { rows = it }
                    (obj["grid_gx_min"] as? JsonPrimitive)?.intOrNull?.let { gxMin = it }
                    (obj["grid_gz_min"] as? JsonPrimitive)?.intOrNull?.let { gzMin = it }
                }
            }
        } else {
            val metaFile = File(dir, "pano_meta.json")
            if (metaFile.isFile) {
                runCatching {
                    val obj = mapMetaJson.parseToJsonElement(metaFile.readText(Charsets.UTF_8)) as? JsonObject
                    if (obj != null) {
                        (obj["grid_w"] as? JsonPrimitive)?.intOrNull?.takeIf { it > 0 }?.let { cols = it }
                        (obj["grid_h"] as? JsonPrimitive)?.intOrNull?.takeIf { it > 0 }?.let { rows = it }
                    }
                }
            }
        }
        val opts = BitmapFactory.Options().apply { inSampleSize = 4 }
        val bmp = BitmapFactory.decodeFile(panoFile.absolutePath, opts) ?: continue
        return CachedIslandMapPreview(
            islandId = dir.name,
            cols = cols,
            rows = rows,
            gxMin = gxMin,
            gzMin = gzMin,
            bitmap = bmp.asImageBitmap(),
        )
    }
    return null
}

/**
 * 岛屿地图点击选址弹窗：展示本地缓存岛屿全景图并叠加蓝图实际占地绿框，
 * 支持直接点击地图任意空地（如地图右上方）选址或手动精确微调 `(gx, gz)`。
 */
@Composable
internal fun BlueprintMapLocationPickerDialog(
    piRoot: File?,
    initialAnchorGx: Int,
    initialAnchorGz: Int,
    blueprintWidth: Int,
    blueprintHeight: Int,
    onConfirm: (anchorGx: Int, anchorGz: Int) -> Unit,
    onDismiss: () -> Unit,
) {
    var loading by remember { mutableStateOf(true) }
    var preview by remember { mutableStateOf<CachedIslandMapPreview?>(null) }
    var selectedGx by remember { mutableIntStateOf(initialAnchorGx) }
    var selectedGz by remember { mutableIntStateOf(initialAnchorGz) }
    var gxText by remember { mutableStateOf(initialAnchorGx.toString()) }
    var gzText by remember { mutableStateOf(initialAnchorGz.toString()) }

    LaunchedEffect(piRoot) {
        loading = true
        preview = withContext(MaaDispatchers.IO) { loadFirstCachedIslandPreview(piRoot) }
        loading = false
    }

    Dialog(
        onDismissRequest = onDismiss,
        properties = DialogProperties(usePlatformDefaultWidth = false),
    ) {
        Surface(
            modifier = Modifier
                .fillMaxWidth(0.92f)
                .heightIn(max = 620.dp),
            shape = RoundedCornerShape(16.dp),
            color = MaterialTheme.colorScheme.surface,
            tonalElevation = 6.dp,
        ) {
            BoxWithConstraints(modifier = Modifier.padding(14.dp)) {
                val isWide = maxWidth >= 600.dp
                val mapBox: @Composable (Modifier) -> Unit = { mod ->
                    Box(
                        modifier = mod
                            .clip(RoundedCornerShape(12.dp))
                            .background(MaterialTheme.colorScheme.surfaceContainerLow)
                            .border(1.dp, MaterialTheme.colorScheme.outlineVariant, RoundedCornerShape(12.dp)),
                        contentAlignment = Alignment.Center,
                    ) {
                        val map = preview
                        when {
                            loading -> CircularProgressIndicator()
                            map == null -> Text(
                                text = stringResource(R.string.blueprint_location_no_cached_map),
                                style = MaterialTheme.typography.bodySmall,
                                color = MaterialTheme.colorScheme.onSurfaceVariant,
                                modifier = Modifier.padding(16.dp),
                            )

                            else -> {
                                val ratio = map.cols.toFloat() / map.rows.coerceAtLeast(1).toFloat()
                                Box(
                                    modifier = Modifier
                                        .fillMaxSize()
                                        .padding(4.dp),
                                    contentAlignment = Alignment.Center,
                                ) {
                                    Box(
                                        modifier = Modifier
                                            .aspectRatio(ratio)
                                            .fillMaxSize()
                                            .pointerInput(map, blueprintWidth, blueprintHeight) {
                                                detectTapGestures { pos ->
                                                    val fx = (pos.x / size.width.coerceAtLeast(1)).coerceIn(0f, 0.9999f)
                                                    val fy = (pos.y / size.height.coerceAtLeast(1)).coerceIn(0f, 0.9999f)
                                                    val col = floor(fx * map.cols).toInt()
                                                    val row = floor(fy * map.rows).toInt()
                                                    val centerGx = map.gxMin + col
                                                    val centerGz = map.gzMin + map.rows - 1 - row
                                                    val topLeftGx = centerGx - blueprintWidth / 2
                                                    val topLeftGz = centerGz + blueprintHeight / 2
                                                    selectedGx = topLeftGx
                                                    selectedGz = topLeftGz
                                                    gxText = topLeftGx.toString()
                                                    gzText = topLeftGz.toString()
                                                }
                                            },
                                    ) {
                                        Image(
                                            bitmap = map.bitmap,
                                            contentDescription = null,
                                            contentScale = ContentScale.FillBounds,
                                            modifier = Modifier.fillMaxSize(),
                                        )
                                        Canvas(modifier = Modifier.fillMaxSize()) {
                                            val tileW = size.width / map.cols.toFloat()
                                            val tileH = size.height / map.rows.toFloat()
                                            val c0 = (selectedGx - map.gxMin).toFloat()
                                            val r0 = (map.gzMin + map.rows - 1 - selectedGz).toFloat()
                                            val rx = c0 * tileW
                                            val ry = r0 * tileH
                                            val rw = (blueprintWidth.coerceAtLeast(1) * tileW).coerceAtLeast(10f)
                                            val rh = (blueprintHeight.coerceAtLeast(1) * tileH).coerceAtLeast(10f)
                                            drawRect(
                                                color = Color(0x5522C55E),
                                                topLeft = Offset(rx, ry),
                                                size = Size(rw, rh),
                                            )
                                            drawRect(
                                                color = Color(0xFF16A34A),
                                                topLeft = Offset(rx, ry),
                                                size = Size(rw, rh),
                                                style = Stroke(width = 3f),
                                            )
                                        }
                                    }
                                }
                            }
                        }
                    }
                }

                val infoPane: @Composable (Modifier) -> Unit = { mod ->
                    Column(
                        modifier = mod,
                        verticalArrangement = Arrangement.spacedBy(8.dp),
                    ) {
                        Text(
                            text = stringResource(R.string.blueprint_location_picker_title),
                            style = MaterialTheme.typography.titleMedium,
                            fontWeight = FontWeight.SemiBold,
                        )
                        Text(
                            text = stringResource(
                                R.string.blueprint_location_picker_hint,
                                blueprintWidth,
                                blueprintHeight,
                            ),
                            style = MaterialTheme.typography.bodySmall,
                            color = MaterialTheme.colorScheme.onSurfaceVariant,
                        )
                        Row(
                            modifier = Modifier.fillMaxWidth(),
                            horizontalArrangement = Arrangement.spacedBy(8.dp),
                        ) {
                            OutlinedTextField(
                                value = gxText,
                                onValueChange = { raw ->
                                    val clean = raw.filter { it.isDigit() || it == '-' }.take(6)
                                    gxText = clean
                                    clean.toIntOrNull()?.let { selectedGx = it }
                                },
                                label = { Text("gx") },
                                singleLine = true,
                                keyboardOptions = KeyboardOptions(keyboardType = KeyboardType.Number),
                                modifier = Modifier.weight(1f),
                            )
                            OutlinedTextField(
                                value = gzText,
                                onValueChange = { raw ->
                                    val clean = raw.filter { it.isDigit() || it == '-' }.take(6)
                                    gzText = clean
                                    clean.toIntOrNull()?.let { selectedGz = it }
                                },
                                label = { Text("gz") },
                                singleLine = true,
                                keyboardOptions = KeyboardOptions(keyboardType = KeyboardType.Number),
                                modifier = Modifier.weight(1f),
                            )
                        }
                        Surface(
                            shape = RoundedCornerShape(10.dp),
                            color = MaterialTheme.colorScheme.surfaceContainerLow,
                            border = BorderStroke(1.dp, MaterialTheme.colorScheme.outlineVariant),
                        ) {
                            Text(
                                text = stringResource(
                                    R.string.blueprint_location_range_preview,
                                    selectedGx,
                                    selectedGx + blueprintWidth - 1,
                                    selectedGz - blueprintHeight + 1,
                                    selectedGz,
                                ),
                                style = MaterialTheme.typography.labelMedium,
                                modifier = Modifier.padding(horizontal = 10.dp, vertical = 8.dp),
                            )
                        }
                        Spacer(modifier = Modifier.weight(1f, fill = isWide))
                        Row(
                            modifier = Modifier.fillMaxWidth(),
                            horizontalArrangement = Arrangement.End,
                        ) {
                            TextButton(onClick = onDismiss) {
                                Text(stringResource(R.string.dialog_cancel))
                            }
                            Spacer(modifier = Modifier.width(8.dp))
                            MaaButton(onClick = { onConfirm(selectedGx, selectedGz) }) {
                                Text(stringResource(R.string.blueprint_location_confirm))
                            }
                        }
                    }
                }

                if (isWide) {
                    Row(
                        modifier = Modifier
                            .fillMaxWidth()
                            .height(420.dp),
                        horizontalArrangement = Arrangement.spacedBy(12.dp),
                    ) {
                        mapBox(Modifier.weight(1.35f).fillMaxHeight())
                        infoPane(Modifier.weight(1f).fillMaxHeight())
                    }
                } else {
                    Column(
                        modifier = Modifier.fillMaxWidth(),
                        verticalArrangement = Arrangement.spacedBy(10.dp),
                    ) {
                        mapBox(Modifier.fillMaxWidth().height(240.dp))
                        infoPane(Modifier.fillMaxWidth())
                    }
                }
            }
        }
    }
}
