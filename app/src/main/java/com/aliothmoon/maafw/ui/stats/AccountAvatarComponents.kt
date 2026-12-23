package com.aliothmoon.maafw.ui.stats

import android.widget.Toast
import androidx.activity.compose.rememberLauncherForActivityResult
import androidx.activity.result.PickVisualMediaRequest
import androidx.activity.result.contract.ActivityResultContracts
import androidx.compose.foundation.BorderStroke
import androidx.compose.foundation.Image
import androidx.compose.foundation.background
import androidx.compose.foundation.border
import androidx.compose.foundation.clickable
import androidx.compose.foundation.layout.Arrangement
import androidx.compose.foundation.layout.Box
import androidx.compose.foundation.layout.Column
import androidx.compose.foundation.layout.PaddingValues
import androidx.compose.foundation.layout.Row
import androidx.compose.foundation.layout.Spacer
import androidx.compose.foundation.layout.fillMaxSize
import androidx.compose.foundation.layout.fillMaxWidth
import androidx.compose.foundation.layout.padding
import androidx.compose.foundation.layout.size
import androidx.compose.foundation.layout.width
import androidx.compose.foundation.lazy.LazyRow
import androidx.compose.foundation.lazy.items
import androidx.compose.foundation.rememberScrollState
import androidx.compose.foundation.shape.CircleShape
import androidx.compose.foundation.verticalScroll
import androidx.compose.material.icons.Icons
import androidx.compose.material.icons.outlined.CameraAlt
import androidx.compose.material.icons.outlined.Check
import androidx.compose.material.icons.outlined.PersonOutline
import androidx.compose.material.icons.outlined.PhotoLibrary
import androidx.compose.material.icons.outlined.RestartAlt
import androidx.compose.material3.AlertDialog
import androidx.compose.material3.CircularProgressIndicator
import androidx.compose.material3.Icon
import androidx.compose.material3.MaterialTheme
import androidx.compose.material3.OutlinedTextField
import androidx.compose.material3.Surface
import androidx.compose.material3.Text
import androidx.compose.material3.TextButton
import androidx.compose.runtime.Composable
import androidx.compose.runtime.DisposableEffect
import androidx.compose.runtime.getValue
import androidx.compose.runtime.mutableStateOf
import androidx.compose.runtime.produceState
import androidx.compose.runtime.remember
import androidx.compose.runtime.rememberCoroutineScope
import androidx.compose.runtime.setValue
import androidx.compose.ui.Alignment
import androidx.compose.ui.Modifier
import androidx.compose.ui.draw.clip
import androidx.compose.ui.graphics.ImageBitmap
import androidx.compose.ui.layout.ContentScale
import androidx.compose.ui.platform.LocalContext
import androidx.compose.ui.platform.LocalInspectionMode
import androidx.compose.ui.res.stringResource
import androidx.compose.ui.semantics.Role
import androidx.compose.ui.semantics.contentDescription
import androidx.compose.ui.semantics.role
import androidx.compose.ui.semantics.selected
import androidx.compose.ui.semantics.semantics
import androidx.compose.ui.text.style.TextOverflow
import androidx.compose.ui.unit.Dp
import androidx.compose.ui.unit.dp
import androidx.compose.ui.window.DialogProperties
import com.aliothmoon.maafw.R
import com.aliothmoon.maafw.stats.AccountAvatarStore
import com.aliothmoon.maafw.stats.AccountProfileEntry
import com.aliothmoon.maafw.stats.AccountScopedStats
import com.aliothmoon.maafw.stats.AccountScopedStatsBus
import com.aliothmoon.maafw.stats.StagedAvatarResult
import com.aliothmoon.maafw.theme.OpaqueTheme
import com.aliothmoon.maafw.ui.components.MaaOutlinedButton
import com.aliothmoon.maafw.ui.handbook.HandbookIconCatalog
import com.aliothmoon.maafw.ui.handbook.HandbookItemIcon
import java.io.File
import java.util.concurrent.atomic.AtomicBoolean
import java.util.concurrent.atomic.AtomicLong
import java.util.concurrent.atomic.AtomicReference
import kotlinx.coroutines.CoroutineScope
import kotlinx.coroutines.Dispatchers
import kotlinx.coroutines.NonCancellable
import kotlinx.coroutines.launch
import kotlinx.coroutines.withContext

/** 编辑弹窗内头像草稿态：所有状态互斥，未保存前绝不污染磁盘既有 `avatar.png`。 */
private sealed interface AvatarDraft {
    data object KeepExistingPhoto : AvatarDraft
    data class StagedPhoto(val file: File) : AvatarDraft
    data class PresetIcon(val iconName: String) : AvatarDraft
    data object Default : AvatarDraft
}

/**
 * 统一圆形账号头像徽章（触发条、下拉列表与编辑弹窗实时预览共用）。
 * 渲染优先级：暂存预览图 -> 已提交相册图（内存 LRU + IO 异步解码） -> 内置图鉴图标 -> 默认人像占位。
 */
@Composable
internal fun AccountAvatarBadge(
    entry: AccountProfileEntry?,
    size: Dp,
    modifier: Modifier = Modifier,
    showBorder: Boolean = true,
    selectedOverlay: Boolean = false,
    stagedFile: File? = null,
) {
    val inspectionMode = LocalInspectionMode.current
    val stagedBitmap by produceState<ImageBitmap?>(null, stagedFile, inspectionMode) {
        value = if (inspectionMode || stagedFile == null) null else AccountAvatarStore.loadStagedPreviewBitmap(stagedFile)
    }
    val committedEntry = entry?.takeIf { stagedFile == null && it.avatarFileName.isNotEmpty() && !inspectionMode }
    val cacheKey = remember(committedEntry?.accountKey, committedEntry?.avatarFileName, committedEntry?.avatarToken) {
        committedEntry?.let { AccountAvatarStore.cacheKeyFor(it.accountKey, it.avatarFileName, it.avatarToken) }.orEmpty()
    }
    val committedFile = remember(committedEntry?.accountKey) {
        committedEntry?.let { AccountScopedStatsBus.accountAvatarFile(it.accountKey) }
    }
    val initialCached = remember(cacheKey) {
        if (cacheKey.isNotEmpty()) AccountAvatarStore.getCachedAvatarBitmap(cacheKey) else null
    }
    val committedBitmap by produceState(initialCached, cacheKey, committedFile) {
        value = if (cacheKey.isEmpty() || committedFile == null) {
            null
        } else {
            AccountAvatarStore.getCachedAvatarBitmap(cacheKey)
                ?: AccountAvatarStore.loadAvatarBitmap(committedFile, cacheKey)
        }
    }

    val photoBitmap = if (stagedFile != null) stagedBitmap else committedBitmap
    val presetIconName = if (stagedFile == null) entry?.avatarIconName.orEmpty() else ""
    val containerColor = when {
        photoBitmap != null -> MaterialTheme.colorScheme.surfaceContainerHigh
        presetIconName.isNotEmpty() -> MaterialTheme.colorScheme.secondaryContainer.copy(alpha = 0.65f)
        else -> MaterialTheme.colorScheme.primaryContainer
    }
    val borderStroke = if (showBorder) {
        val color = if (selectedOverlay) MaterialTheme.colorScheme.primary.copy(alpha = 0.85f)
        else MaterialTheme.colorScheme.outlineVariant.copy(alpha = 0.72f)
        BorderStroke(1.dp, color)
    } else null

    Box(modifier = modifier.size(size)) {
        Surface(modifier = Modifier.fillMaxSize(), shape = CircleShape, color = containerColor, border = borderStroke) {
            Box(modifier = Modifier.fillMaxSize(), contentAlignment = Alignment.Center) {
                when {
                    photoBitmap != null -> Image(
                        bitmap = photoBitmap,
                        contentDescription = null,
                        contentScale = ContentScale.Crop,
                        modifier = Modifier.fillMaxSize().clip(CircleShape),
                    )
                    presetIconName.isNotEmpty() -> HandbookItemIcon(
                        itemName = presetIconName,
                        size = size * 0.78f,
                        contentDescription = null,
                        fallback = { DefaultAccountPersonIcon(size) },
                    )
                    else -> DefaultAccountPersonIcon(size)
                }
            }
        }
        if (selectedOverlay) {
            Box(
                modifier = Modifier.align(Alignment.BottomEnd).size(13.dp).clip(CircleShape)
                    .background(MaterialTheme.colorScheme.primary)
                    .border(1.dp, MaterialTheme.colorScheme.surface, CircleShape),
                contentAlignment = Alignment.Center,
            ) {
                Icon(Icons.Outlined.Check, contentDescription = null, tint = MaterialTheme.colorScheme.onPrimary, modifier = Modifier.size(9.dp))
            }
        }
    }
}

@Composable
private fun DefaultAccountPersonIcon(size: Dp) {
    Icon(
        imageVector = Icons.Outlined.PersonOutline,
        contentDescription = null,
        tint = MaterialTheme.colorScheme.onPrimaryContainer,
        modifier = Modifier.size(size * 0.54f),
    )
}

/** 「修改账号」弹窗：相册选图（暂存预览、取消零污染）、内置精选图标、恢复默认与名称编辑。 */
@Composable
internal fun AccountEditDialog(
    entry: AccountProfileEntry,
    onDismiss: () -> Unit,
) {
    val context = LocalContext.current
    val appContext = remember(context) { context.applicationContext ?: context }
    val scope = rememberCoroutineScope()

    var aliasInput by remember(entry.accountKey) { mutableStateOf(entry.alias) }
    var avatarDraft by remember(entry.accountKey) {
        mutableStateOf<AvatarDraft>(
            when {
                entry.avatarFileName.isNotEmpty() -> AvatarDraft.KeepExistingPhoto
                entry.avatarIconName.isNotEmpty() -> AvatarDraft.PresetIcon(entry.avatarIconName)
                else -> AvatarDraft.Default
            },
        )
    }
    var isStaging by remember { mutableStateOf(false) }
    var isSaving by remember { mutableStateOf(false) }

    // 原子引用跟踪暂存文件、保存态与弹窗存活，避免 onDispose 捕获陈旧快照或与 NonCancellable 保存竞态删文件
    val pendingStagedHolder = remember { AtomicReference<File?>(null) }
    val committedFlag = remember { AtomicBoolean(false) }
    val savingFlag = remember { AtomicBoolean(false) }
    val dialogAlive = remember { AtomicBoolean(true) }
    val pickGeneration = remember { AtomicLong(0L) }
    val deleteTempAsync: (File?) -> Unit = remember {
        { file -> if (file != null) CoroutineScope(Dispatchers.IO).launch { AccountAvatarStore.deleteStagedAvatar(file) } }
    }

    DisposableEffect(Unit) {
        onDispose {
            dialogAlive.set(false)
            if (!committedFlag.get() && !savingFlag.get()) deleteTempAsync(pendingStagedHolder.getAndSet(null))
        }
    }

    val presetIcons by produceState(HandbookIconCatalog.cachedOrNull()?.accountAvatarPresets.orEmpty(), appContext) {
        if (value.isEmpty()) value = withContext(Dispatchers.IO) { HandbookIconCatalog.fromAssets(appContext).accountAvatarPresets }
    }

    val invalidImageMessage = stringResource(R.string.account_avatar_invalid_image)
    val saveFailedMessage = stringResource(R.string.account_avatar_save_failed)
    val tapChangeAvatarCd = stringResource(R.string.account_avatar_tap_change_cd)

    val pickVisualMediaLauncher = rememberLauncherForActivityResult(ActivityResultContracts.PickVisualMedia()) { uri ->
        if (uri == null) return@rememberLauncherForActivityResult
        val reqGen = pickGeneration.incrementAndGet()
        isStaging = true
        scope.launch {
            val result = AccountAvatarStore.stagePickedAvatar(appContext, uri)
            if (!dialogAlive.get() || reqGen != pickGeneration.get()) {
                if (result is StagedAvatarResult.Ready) deleteTempAsync(result.file)
                return@launch
            }
            isStaging = false
            when (result) {
                is StagedAvatarResult.Ready -> {
                    val prev = pendingStagedHolder.getAndSet(result.file)
                    if (prev != null && prev != result.file) deleteTempAsync(prev)
                    avatarDraft = AvatarDraft.StagedPhoto(result.file)
                }
                StagedAvatarResult.TooLarge, StagedAvatarResult.InvalidImage, StagedAvatarResult.IoError ->
                    Toast.makeText(appContext, invalidImageMessage, Toast.LENGTH_SHORT).show()
            }
        }
    }

    val launchPhotoPicker: () -> Unit = {
        if (!isStaging && !isSaving) {
            pickVisualMediaLauncher.launch(PickVisualMediaRequest(ActivityResultContracts.PickVisualMedia.ImageOnly))
        }
    }
    val switchToNonPhotoDraft: (AvatarDraft) -> Unit = { next ->
        pickGeneration.incrementAndGet()
        deleteTempAsync(pendingStagedHolder.getAndSet(null))
        avatarDraft = next
    }
    val handleCancel: () -> Unit = {
        if (!isSaving) {
            pickGeneration.incrementAndGet()
            deleteTempAsync(pendingStagedHolder.getAndSet(null))
            onDismiss()
        }
    }
    val handleSave: () -> Unit = {
        if (!isSaving && !isStaging) {
            val draftSnapshot = avatarDraft
            val aliasSnapshot = aliasInput
            savingFlag.set(true)
            isSaving = true
            scope.launch {
                val saved = try {
                    persistAccountProfileDraft(entry, aliasSnapshot, draftSnapshot, pendingStagedHolder)
                } finally {
                    savingFlag.set(false)
                    if (!dialogAlive.get() && !committedFlag.get()) deleteTempAsync(pendingStagedHolder.getAndSet(null))
                    isSaving = false
                }
                if (!dialogAlive.get()) return@launch
                if (saved) {
                    committedFlag.set(true)
                    onDismiss()
                } else {
                    Toast.makeText(appContext, saveFailedMessage, Toast.LENGTH_SHORT).show()
                }
            }
        }
    }

    val previewEntry = when (val draft = avatarDraft) {
        AvatarDraft.KeepExistingPhoto -> entry
        is AvatarDraft.PresetIcon -> entry.copy(avatarFileName = "", avatarIconName = draft.iconName)
        is AvatarDraft.StagedPhoto, AvatarDraft.Default -> null
    }

    OpaqueTheme {
        AlertDialog(
            onDismissRequest = handleCancel,
            properties = DialogProperties(dismissOnBackPress = !isSaving, dismissOnClickOutside = !isSaving),
            title = { Text(stringResource(R.string.account_edit_dialog_title)) },
            text = {
                Column(
                    modifier = Modifier.fillMaxWidth().verticalScroll(rememberScrollState()),
                    verticalArrangement = Arrangement.spacedBy(14.dp),
                ) {
                    AvatarPreviewHeader(
                        previewEntry = previewEntry,
                        stagedFile = (avatarDraft as? AvatarDraft.StagedPhoto)?.file,
                        isStaging = isStaging,
                        isSaving = isSaving,
                        canResetDefault = avatarDraft != AvatarDraft.Default,
                        tapChangeAvatarCd = tapChangeAvatarCd,
                        onPickPhoto = launchPhotoPicker,
                        onResetDefault = { switchToNonPhotoDraft(AvatarDraft.Default) },
                    )
                    if (presetIcons.isNotEmpty()) {
                        PresetAvatarRow(
                            presetIcons = presetIcons,
                            selectedIcon = (avatarDraft as? AvatarDraft.PresetIcon)?.iconName,
                            enabled = !isStaging && !isSaving,
                            onSelectPreset = { switchToNonPhotoDraft(AvatarDraft.PresetIcon(it)) },
                        )
                    }
                    OutlinedTextField(
                        value = aliasInput,
                        onValueChange = { if (it.length <= AccountScopedStats.MAX_ALIAS_LENGTH) aliasInput = it },
                        singleLine = true,
                        enabled = !isSaving,
                        modifier = Modifier.fillMaxWidth(),
                        label = { Text(stringResource(R.string.account_avatar_name_label)) },
                        placeholder = { Text(stringResource(R.string.account_rename_placeholder)) },
                    )
                }
            },
            confirmButton = {
                TextButton(enabled = !isSaving && !isStaging, onClick = handleSave) { Text(stringResource(R.string.common_save)) }
            },
            dismissButton = {
                TextButton(enabled = !isSaving, onClick = handleCancel) { Text(stringResource(R.string.dialog_cancel)) }
            },
        )
    }
}

@Composable
private fun AvatarPreviewHeader(
    previewEntry: AccountProfileEntry?,
    stagedFile: File?,
    isStaging: Boolean,
    isSaving: Boolean,
    canResetDefault: Boolean,
    tapChangeAvatarCd: String,
    onPickPhoto: () -> Unit,
    onResetDefault: () -> Unit,
) {
    Column(
        modifier = Modifier.fillMaxWidth(),
        horizontalAlignment = Alignment.CenterHorizontally,
        verticalArrangement = Arrangement.spacedBy(10.dp),
    ) {
        Box(
            modifier = Modifier.size(72.dp)
                .semantics { role = Role.Button; contentDescription = tapChangeAvatarCd }
                .clickable(enabled = !isStaging && !isSaving, onClick = onPickPhoto),
            contentAlignment = Alignment.Center,
        ) {
            AccountAvatarBadge(entry = previewEntry, size = 72.dp, stagedFile = stagedFile)
            if (isStaging) {
                Box(
                    modifier = Modifier.fillMaxSize().clip(CircleShape)
                        .background(MaterialTheme.colorScheme.scrim.copy(alpha = 0.42f)),
                    contentAlignment = Alignment.Center,
                ) {
                    CircularProgressIndicator(modifier = Modifier.size(24.dp), strokeWidth = 2.5.dp, color = MaterialTheme.colorScheme.onPrimary)
                }
            } else {
                Box(
                    modifier = Modifier.align(Alignment.BottomEnd).size(22.dp).clip(CircleShape)
                        .background(MaterialTheme.colorScheme.primary)
                        .border(1.5.dp, MaterialTheme.colorScheme.surface, CircleShape),
                    contentAlignment = Alignment.Center,
                ) {
                    Icon(Icons.Outlined.CameraAlt, contentDescription = null, tint = MaterialTheme.colorScheme.onPrimary, modifier = Modifier.size(13.dp))
                }
            }
        }
        Row(
            modifier = Modifier.fillMaxWidth(),
            horizontalArrangement = Arrangement.spacedBy(8.dp, Alignment.CenterHorizontally),
            verticalAlignment = Alignment.CenterVertically,
        ) {
            val buttonPadding = PaddingValues(horizontal = 10.dp, vertical = 6.dp)
            MaaOutlinedButton(onClick = onPickPhoto, enabled = !isStaging && !isSaving, contentPadding = buttonPadding) {
                Icon(Icons.Outlined.PhotoLibrary, contentDescription = null, modifier = Modifier.size(16.dp))
                Spacer(modifier = Modifier.width(6.dp))
                Text(stringResource(R.string.account_avatar_pick_photo), maxLines = 1, overflow = TextOverflow.Ellipsis)
            }
            MaaOutlinedButton(onClick = onResetDefault, enabled = canResetDefault && !isStaging && !isSaving, contentPadding = buttonPadding) {
                Icon(Icons.Outlined.RestartAlt, contentDescription = null, modifier = Modifier.size(16.dp))
                Spacer(modifier = Modifier.width(6.dp))
                Text(stringResource(R.string.account_avatar_reset_default), maxLines = 1, overflow = TextOverflow.Ellipsis)
            }
        }
    }
}

@Composable
private fun PresetAvatarRow(
    presetIcons: List<String>,
    selectedIcon: String?,
    enabled: Boolean,
    onSelectPreset: (String) -> Unit,
) {
    Column(modifier = Modifier.fillMaxWidth(), verticalArrangement = Arrangement.spacedBy(6.dp)) {
        Text(stringResource(R.string.account_avatar_presets_label), style = MaterialTheme.typography.labelMedium, color = MaterialTheme.colorScheme.onSurfaceVariant)
        LazyRow(
            modifier = Modifier.fillMaxWidth(),
            horizontalArrangement = Arrangement.spacedBy(4.dp),
            contentPadding = PaddingValues(horizontal = 2.dp),
        ) {
            items(items = presetIcons, key = { it }) { presetName ->
                val isSelected = selectedIcon == presetName
                Box(
                    modifier = Modifier.size(48.dp).clip(CircleShape)
                        .semantics { role = Role.Button; selected = isSelected }
                        .clickable(enabled = enabled) { onSelectPreset(presetName) },
                    contentAlignment = Alignment.Center,
                ) {
                    Surface(
                        modifier = Modifier.size(40.dp),
                        shape = CircleShape,
                        color = if (isSelected) MaterialTheme.colorScheme.primaryContainer else MaterialTheme.colorScheme.surfaceVariant.copy(alpha = 0.55f),
                        border = BorderStroke(
                            width = if (isSelected) 2.dp else 1.dp,
                            color = if (isSelected) MaterialTheme.colorScheme.primary else MaterialTheme.colorScheme.outlineVariant.copy(alpha = 0.65f),
                        ),
                    ) {
                        Box(modifier = Modifier.fillMaxSize().padding(4.dp), contentAlignment = Alignment.Center) {
                            HandbookItemIcon(
                                itemName = presetName,
                                size = 30.dp,
                                contentDescription = presetName,
                                fallback = { DefaultAccountPersonIcon(24.dp) },
                            )
                        }
                    }
                }
            }
        }
    }
}

private suspend fun persistAccountProfileDraft(
    entry: AccountProfileEntry,
    aliasInput: String,
    draft: AvatarDraft,
    pendingStagedHolder: AtomicReference<File?>,
): Boolean = withContext(Dispatchers.IO + NonCancellable) {
    if (draft is AvatarDraft.StagedPhoto) {
        val destFile = AccountScopedStatsBus.accountAvatarFile(entry.accountKey) ?: return@withContext false
        val nextToken = maxOf(System.currentTimeMillis(), entry.avatarToken + 1L)
        val committed = AccountAvatarStore.commitStagedAvatarTransactionally(
            stagedFile = draft.file,
            destFile = destFile,
            commitProfile = {
                AccountScopedStatsBus.updateAccountProfile(
                    accountKey = entry.accountKey,
                    newAlias = aliasInput,
                    avatarFileName = AccountScopedStats.AVATAR_FILE_NAME,
                    avatarIconName = "",
                    avatarToken = nextToken,
                )
            },
        )
        if (committed) {
            pendingStagedHolder.compareAndSet(draft.file, null)
        }
        return@withContext committed
    }
    val (fileName, iconName) = when (draft) {
        AvatarDraft.KeepExistingPhoto -> entry.avatarFileName to ""
        is AvatarDraft.PresetIcon -> "" to draft.iconName
        AvatarDraft.Default -> "" to ""
        is AvatarDraft.StagedPhoto -> error("unreachable")
    }
    val ok = AccountScopedStatsBus.updateAccountProfile(entry.accountKey, aliasInput, fileName, iconName, entry.avatarToken)
    if (ok) AccountAvatarStore.deleteStagedAvatar(pendingStagedHolder.getAndSet(null))
    ok
}
