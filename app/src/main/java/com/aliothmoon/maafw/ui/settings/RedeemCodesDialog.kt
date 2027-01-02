package com.aliothmoon.maafw.ui.settings

import com.aliothmoon.maafw.ui.components.PetitHelpButton
import android.content.ClipData
import android.content.ClipboardManager
import android.content.Context
import android.widget.Toast
import androidx.compose.foundation.BorderStroke
import androidx.compose.foundation.background
import androidx.compose.foundation.clickable
import androidx.compose.foundation.interaction.MutableInteractionSource
import androidx.compose.foundation.layout.Arrangement
import androidx.compose.foundation.layout.Box
import androidx.compose.foundation.layout.Column
import androidx.compose.foundation.layout.ExperimentalLayoutApi
import androidx.compose.foundation.layout.FlowRow
import androidx.compose.foundation.layout.PaddingValues
import androidx.compose.foundation.layout.Row
import androidx.compose.foundation.layout.Spacer
import androidx.compose.foundation.layout.fillMaxSize
import androidx.compose.foundation.layout.fillMaxWidth
import androidx.compose.foundation.layout.heightIn
import androidx.compose.foundation.layout.padding
import androidx.compose.foundation.layout.size
import androidx.compose.foundation.layout.systemBarsPadding
import androidx.compose.foundation.layout.width
import androidx.compose.foundation.layout.widthIn
import androidx.compose.foundation.lazy.LazyColumn
import androidx.compose.foundation.lazy.items
import androidx.compose.foundation.lazy.rememberLazyListState
import androidx.compose.foundation.shape.RoundedCornerShape
import androidx.compose.material.icons.Icons
import androidx.compose.material.icons.outlined.ArrowDropDown
import androidx.compose.material.icons.outlined.CardGiftcard
import androidx.compose.material.icons.outlined.Check
import androidx.compose.material.icons.outlined.Clear
import androidx.compose.material.icons.outlined.ContentCopy
import androidx.compose.material.icons.outlined.Refresh
import androidx.compose.material.icons.outlined.Restore
import androidx.compose.material3.CircularProgressIndicator
import androidx.compose.material3.DropdownMenu
import androidx.compose.material3.DropdownMenuItem
import androidx.compose.material3.ExperimentalMaterial3Api
import androidx.compose.material3.HorizontalDivider
import androidx.compose.material3.Icon
import androidx.compose.material3.IconButton
import androidx.compose.material3.MaterialTheme
import androidx.compose.material3.OutlinedTextField
import androidx.compose.material3.Scaffold
import androidx.compose.material3.Surface
import androidx.compose.material3.Switch
import androidx.compose.material3.Text
import androidx.compose.material3.TextButton
import androidx.compose.material3.TopAppBar
import androidx.compose.material3.TopAppBarDefaults
import androidx.compose.runtime.Composable
import androidx.compose.runtime.LaunchedEffect
import androidx.compose.runtime.getValue
import androidx.compose.runtime.mutableStateOf
import androidx.compose.runtime.remember
import androidx.compose.runtime.rememberCoroutineScope
import androidx.compose.runtime.saveable.rememberSaveable
import androidx.compose.runtime.setValue
import androidx.compose.ui.Alignment
import androidx.compose.ui.Modifier
import androidx.compose.ui.draw.clip
import androidx.compose.ui.graphics.Color
import androidx.compose.ui.platform.LocalContext
import androidx.compose.ui.res.stringResource
import androidx.compose.ui.text.font.FontFamily
import androidx.compose.ui.text.font.FontWeight
import androidx.compose.ui.text.style.TextOverflow
import androidx.compose.ui.unit.dp
import androidx.compose.ui.window.Dialog
import androidx.compose.ui.window.DialogProperties
import androidx.lifecycle.compose.collectAsStateWithLifecycle
import com.aliothmoon.maafw.R
import com.aliothmoon.maafw.capability.RedeemCodeStore
import com.aliothmoon.maafw.redeem.CrossCheckedCustomCode
import com.aliothmoon.maafw.redeem.CustomCodeCrossStatus
import com.aliothmoon.maafw.redeem.CustomHistoryRecordItem
import com.aliothmoon.maafw.redeem.RedeemCatalogSource
import com.aliothmoon.maafw.redeem.RedeemCodeCrossChecker
import com.aliothmoon.maafw.redeem.RedeemCodeEntry
import com.aliothmoon.maafw.redeem.RedeemCodeOutcome
import com.aliothmoon.maafw.redeem.RedeemCodeRecord
import com.aliothmoon.maafw.redeem.RedeemCodeSyncRepository
import com.aliothmoon.maafw.redeem.RedeemSyncResult
import com.aliothmoon.maafw.settings.AppSettingsManager
import com.aliothmoon.maafw.theme.MaaDesignTokens
import com.aliothmoon.maafw.theme.MaaIcons
import com.aliothmoon.maafw.theme.MaaTheme
import com.aliothmoon.maafw.theme.MaaTone
import com.aliothmoon.maafw.theme.OpaqueTheme
import com.aliothmoon.maafw.theme.cardBorderOf
import com.aliothmoon.maafw.ui.components.MaaButton
import com.aliothmoon.maafw.ui.components.MaaChoiceChip
import com.aliothmoon.maafw.ui.components.MaaOutlinedButton
import com.aliothmoon.maafw.ui.components.MaaToneBadge
import com.aliothmoon.maafw.ui.components.noticeLazyScrollbar
import java.util.Locale
import kotlinx.coroutines.Dispatchers
import kotlinx.coroutines.launch
import kotlinx.coroutines.withContext
import kotlinx.serialization.json.intOrNull
import kotlinx.serialization.json.jsonPrimitive
import org.koin.compose.koinInject

private enum class RedeemFilterTab {
    PENDING,
    ALL,
    DONE,
    EXPIRED,
}

private val RedeemDialogCorner = 24.dp
private val RedeemDialogMaxWidth = 540.dp
private val RedeemScrimColor = Color.Black.copy(alpha = 0.62f)

/**
 * 全屏二级页面：按需在线兑换码同步、UTC+8 过期过滤与哈希分账号已兑记录管理。
 * 进入页面仅做纯离线磁盘加载（零静默联网），仅用户点击“立即同步在线码”才发起 HTTPS 请求。
 */
@OptIn(ExperimentalMaterial3Api::class)
@Composable
fun RedeemCodesScreen(
    onBack: () -> Unit,
    modifier: Modifier = Modifier,
) {
    Scaffold(
        modifier = modifier.fillMaxSize(),
        containerColor = MaterialTheme.colorScheme.background,
        topBar = {
            TopAppBar(
                colors = TopAppBarDefaults.topAppBarColors(
                    containerColor = MaterialTheme.colorScheme.background,
                    titleContentColor = MaterialTheme.colorScheme.onBackground,
                ),
                title = {
                    Text(
                        text = stringResource(R.string.redeem_sync_dialog_title),
                        maxLines = 1,
                        overflow = TextOverflow.Ellipsis,
                    )
                },
                navigationIcon = {
                    IconButton(onClick = onBack) {
                        Icon(
                            imageVector = MaaIcons.ArrowBack,
                            contentDescription = stringResource(R.string.common_back),
                        )
                    }
                },
                actions = {
                    PetitHelpButton(workbenchId = "redeem_codes")
                },
            )
        },
    ) { padding ->
        RedeemCodesBody(
            showSubtitle = true,
            contentPadding = PaddingValues(
                horizontal = MaaDesignTokens.Spacing.lg,
                vertical = MaaDesignTokens.Spacing.md,
            ),
            modifier = Modifier
                .fillMaxSize()
                .padding(padding),
        )
    }
}

/**
 * 弹窗兼容包装：复用 [RedeemCodesBody]，供仍以模态弹窗方式打开的旧入口或独立预览使用。
 */
@Composable
internal fun RedeemCodesDialog(
    onDismiss: () -> Unit,
) {
    Dialog(
        onDismissRequest = onDismiss,
        properties = DialogProperties(
            usePlatformDefaultWidth = false,
            decorFitsSystemWindows = false,
        ),
    ) {
        OpaqueTheme {
            Box(
                modifier = Modifier
                    .fillMaxSize()
                    .background(RedeemScrimColor)
                    .clickable(
                        interactionSource = remember { MutableInteractionSource() },
                        indication = null,
                        onClick = onDismiss,
                    )
                    .systemBarsPadding()
                    .padding(horizontal = 16.dp, vertical = 20.dp),
                contentAlignment = Alignment.Center,
            ) {
                Surface(
                    shape = RoundedCornerShape(RedeemDialogCorner),
                    color = MaterialTheme.colorScheme.surfaceContainerHigh,
                    border = cardBorderOf(MaterialTheme.colorScheme, MaaTheme.style),
                    modifier = Modifier
                        .fillMaxWidth()
                        .widthIn(max = RedeemDialogMaxWidth)
                        .heightIn(min = 340.dp, max = 680.dp)
                        .clickable(
                            interactionSource = remember { MutableInteractionSource() },
                            indication = null,
                            onClick = {},
                        ),
                ) {
                    Column(
                        modifier = Modifier
                            .fillMaxWidth()
                            .padding(20.dp),
                        verticalArrangement = Arrangement.spacedBy(12.dp),
                    ) {
                        // 标题栏
                        Row(
                            modifier = Modifier.fillMaxWidth(),
                            verticalAlignment = Alignment.CenterVertically,
                            horizontalArrangement = Arrangement.spacedBy(10.dp),
                        ) {
                            Icon(
                                imageVector = Icons.Outlined.CardGiftcard,
                                contentDescription = null,
                                tint = MaterialTheme.colorScheme.primary,
                                modifier = Modifier.size(24.dp),
                            )
                            Column(modifier = Modifier.weight(1f)) {
                                Text(
                                    text = stringResource(R.string.redeem_sync_dialog_title),
                                    style = MaterialTheme.typography.titleMedium,
                                    fontWeight = FontWeight.SemiBold,
                                    color = MaterialTheme.colorScheme.onSurface,
                                )
                                Text(
                                    text = stringResource(R.string.redeem_sync_dialog_subtitle),
                                    style = MaterialTheme.typography.bodySmall,
                                    color = MaterialTheme.colorScheme.onSurfaceVariant,
                                )
                            }
                        }

                        RedeemCodesBody(
                            showSubtitle = false,
                            contentPadding = PaddingValues(vertical = 4.dp),
                            modifier = Modifier
                                .fillMaxWidth()
                                .weight(1f, fill = false),
                        )

                        Row(
                            modifier = Modifier.fillMaxWidth(),
                            horizontalArrangement = Arrangement.End,
                        ) {
                            MaaOutlinedButton(onClick = onDismiss) {
                                Text(stringResource(R.string.redeem_sync_action_close))
                            }
                        }
                    }
                }
            }
        }
    }
}

/**
 * 兑换码管理核心主体：统一装在单列 [LazyColumn] 内，确保全屏与紧凑横屏都能顺畅滚动全部区块与列表项。
 */
@OptIn(ExperimentalLayoutApi::class)
@Composable
private fun RedeemCodesBody(
    showSubtitle: Boolean,
    contentPadding: PaddingValues,
    modifier: Modifier = Modifier,
) {
    val context = LocalContext.current
    val scope = rememberCoroutineScope()
    val repository: RedeemCodeSyncRepository = koinInject()
    val appSettings: AppSettingsManager = koinInject()
    val redeemCodeStore: RedeemCodeStore = koinInject()

    val snapshot by repository.state.collectAsStateWithLifecycle()
    val autoSyncBeforeRun by appSettings.redeemAutoSyncBeforeRun.collectAsStateWithLifecycle()
    val selectedAccountSetting by appSettings.redeemSelectedAccountHash.collectAsStateWithLifecycle()

    var syncing by remember { mutableStateOf(false) }
    var activeFilter by rememberSaveable { mutableStateOf(RedeemFilterTab.PENDING) }
    var accountMenuExpanded by remember { mutableStateOf(false) }
    var customInputText by rememberSaveable { mutableStateOf("") }
    var savedCustomCodes by remember { mutableStateOf<List<String>>(emptyList()) }
    var savingCustom by remember { mutableStateOf(false) }
    val listState = rememberLazyListState()

    // 进入视图时仅从本地缓存/内置目录刷新，严禁自动联网。
    LaunchedEffect(repository, redeemCodeStore) {
        val parsed = withContext(Dispatchers.IO) {
            repository.loadOfflineSnapshot()
            val storedCsv = redeemCodeStore.rawCustomCsv()
            RedeemCodeCrossChecker.parseCustomInputTokens(storedCsv)
        }
        savedCustomCodes = parsed
    }

    val effectiveAccountHash = remember(selectedAccountSetting, snapshot) {
        val resolved = RedeemCodeSyncRepository.resolveEffectiveAccountHash(selectedAccountSetting, snapshot)
        if (resolved in snapshot.knownAccountHashes) resolved else RedeemCodeSyncRepository.DEFAULT_ACCOUNT_HASH
    }
    val nowMs = remember(snapshot) { snapshot.nowEpochMs.takeIf { it > 0L } ?: System.currentTimeMillis() }
    val activeRecords = remember(snapshot, effectiveAccountHash) { snapshot.recordsFor(effectiveAccountHash) }
    val activeCount = remember(snapshot, nowMs) { snapshot.activeCatalogEntries(nowMs).size }
    val expiredCount = remember(snapshot, nowMs) { snapshot.expiredCatalogCount(nowMs) }

    val crossCheckSummary = remember(customInputText, snapshot, effectiveAccountHash, nowMs) {
        RedeemCodeCrossChecker.crossCheckCustomInput(
            rawInput = customInputText,
            snapshot = snapshot,
            accountHash = effectiveAccountHash,
            nowMs = nowMs,
        )
    }
    val historicalCustomItems = remember(snapshot, effectiveAccountHash, savedCustomCodes) {
        RedeemCodeCrossChecker.listHistoricalCustomRedeemed(
            snapshot = snapshot,
            accountHash = effectiveAccountHash,
            storedCustomCodes = savedCustomCodes,
        )
    }

    val filteredEntries = remember(snapshot, activeRecords, activeFilter, nowMs) {
        snapshot.catalog.codes.filter { entry ->
            val expired = RedeemCodeSyncRepository.isCodeExpired(entry, nowMs)
            val record = activeRecords[entry.code.uppercase(Locale.ROOT)]
            when (activeFilter) {
                RedeemFilterTab.PENDING -> !expired && record == null
                RedeemFilterTab.ALL -> true
                RedeemFilterTab.DONE -> record != null
                RedeemFilterTab.EXPIRED -> expired
            }
        }
    }

    val sourceLabel = redeemSourceLabel(snapshot.catalog.source)

    LazyColumn(
        state = listState,
        modifier = modifier.noticeLazyScrollbar(listState),
        contentPadding = contentPadding,
        verticalArrangement = Arrangement.spacedBy(12.dp),
    ) {
        if (showSubtitle) {
            item(key = "subtitle") {
                Row(
                    modifier = Modifier.fillMaxWidth(),
                    verticalAlignment = Alignment.CenterVertically,
                    horizontalArrangement = Arrangement.spacedBy(8.dp),
                ) {
                    Icon(
                        imageVector = Icons.Outlined.CardGiftcard,
                        contentDescription = null,
                        tint = MaterialTheme.colorScheme.primary,
                        modifier = Modifier.size(18.dp),
                    )
                    Text(
                        text = stringResource(R.string.redeem_sync_dialog_subtitle),
                        style = MaterialTheme.typography.bodySmall,
                        color = MaterialTheme.colorScheme.onSurfaceVariant,
                    )
                }
            }
        }

        // 元信息与手动同步按钮
        item(key = "meta") {
            Surface(
                shape = RoundedCornerShape(MaaTheme.style.radii.inner),
                color = MaterialTheme.colorScheme.surfaceContainerLow,
                border = cardBorderOf(MaterialTheme.colorScheme, MaaTheme.style),
                modifier = Modifier.fillMaxWidth(),
            ) {
                Column(
                    modifier = Modifier
                        .fillMaxWidth()
                        .padding(12.dp),
                    verticalArrangement = Arrangement.spacedBy(6.dp),
                ) {
                    Text(
                        text = stringResource(
                            R.string.redeem_sync_meta_line_fmt,
                            sourceLabel,
                            activeCount,
                            expiredCount,
                        ),
                        style = MaterialTheme.typography.labelLarge,
                        fontWeight = FontWeight.Medium,
                        color = MaterialTheme.colorScheme.onSurface,
                    )
                    snapshot.catalog.fetchedAt?.takeIf(String::isNotBlank)?.let { ts ->
                        Text(
                            text = stringResource(R.string.redeem_sync_updated_at_fmt, ts),
                            style = MaterialTheme.typography.bodySmall,
                            color = MaterialTheme.colorScheme.onSurfaceVariant,
                        )
                    }
                    snapshot.catalog.author.takeIf(String::isNotBlank)?.let { author ->
                        Text(
                            text = stringResource(R.string.redeem_sync_author_fmt, author),
                            style = MaterialTheme.typography.bodySmall,
                            color = MaterialTheme.colorScheme.onSurfaceVariant,
                        )
                    }
                    Row(
                        modifier = Modifier
                            .fillMaxWidth()
                            .padding(top = 4.dp),
                        verticalAlignment = Alignment.CenterVertically,
                        horizontalArrangement = Arrangement.spacedBy(8.dp),
                    ) {
                        MaaButton(
                            onClick = {
                                if (syncing) return@MaaButton
                                syncing = true
                                scope.launch {
                                    val result = repository.syncOnlineCodes()
                                    syncing = false
                                    val msg = when (result) {
                                        is RedeemSyncResult.Success -> context.getString(
                                            R.string.redeem_sync_toast_success_fmt,
                                            result.activeCount,
                                            result.expiredFilteredCount,
                                        )

                                        is RedeemSyncResult.Failure -> context.getString(
                                            when (result.errorCode) {
                                                RedeemCodeSyncRepository.ERROR_INVALID_SCHEMA ->
                                                    R.string.redeem_sync_toast_error_schema
                                                RedeemCodeSyncRepository.ERROR_RESPONSE_TOO_LARGE ->
                                                    R.string.redeem_sync_toast_error_too_large
                                                RedeemCodeSyncRepository.ERROR_INVALID_URL ->
                                                    R.string.redeem_sync_toast_error_invalid_url
                                                else -> R.string.redeem_sync_toast_error_network
                                            },
                                        )
                                    }
                                    Toast.makeText(context, msg, Toast.LENGTH_SHORT).show()
                                }
                            },
                            enabled = !syncing,
                            modifier = Modifier.weight(1f),
                        ) {
                            if (syncing) {
                                CircularProgressIndicator(
                                    modifier = Modifier.size(16.dp),
                                    strokeWidth = 2.dp,
                                    color = MaterialTheme.colorScheme.onPrimary,
                                )
                                Spacer(Modifier.width(8.dp))
                                Text(stringResource(R.string.redeem_sync_action_syncing))
                            } else {
                                Icon(
                                    imageVector = Icons.Outlined.Refresh,
                                    contentDescription = null,
                                    modifier = Modifier.size(16.dp),
                                )
                                Spacer(Modifier.width(6.dp))
                                Text(stringResource(R.string.redeem_sync_action_sync))
                            }
                        }
                    }
                }
            }
        }

        // 运行前自动同步开关（默认关闭）
        item(key = "auto_sync") {
            Row(
                modifier = Modifier.fillMaxWidth(),
                verticalAlignment = Alignment.CenterVertically,
                horizontalArrangement = Arrangement.spacedBy(12.dp),
            ) {
                Column(modifier = Modifier.weight(1f)) {
                    Text(
                        text = stringResource(R.string.redeem_sync_auto_before_run_title),
                        style = MaterialTheme.typography.bodyMedium,
                        fontWeight = FontWeight.Medium,
                        color = MaterialTheme.colorScheme.onSurface,
                    )
                    Text(
                        text = stringResource(R.string.redeem_sync_auto_before_run_desc),
                        style = MaterialTheme.typography.bodySmall,
                        color = MaterialTheme.colorScheme.onSurfaceVariant,
                    )
                }
                Switch(
                    checked = autoSyncBeforeRun,
                    onCheckedChange = { checked ->
                        scope.launch { appSettings.setRedeemAutoSyncBeforeRun(checked) }
                    },
                )
            }
        }

        // 哈希分账号桶下拉切换（仅展示 default / acct_xxxx，绝无明文 UID）
        item(key = "accounts") {
            Column(verticalArrangement = Arrangement.spacedBy(6.dp)) {
                Row(
                    modifier = Modifier.fillMaxWidth(),
                    verticalAlignment = Alignment.CenterVertically,
                    horizontalArrangement = Arrangement.SpaceBetween,
                ) {
                    Text(
                        text = stringResource(R.string.redeem_sync_account_section_title),
                        style = MaterialTheme.typography.labelLarge,
                        fontWeight = FontWeight.SemiBold,
                        color = MaterialTheme.colorScheme.onSurface,
                    )
                    if (activeRecords.isNotEmpty()) {
                        TextButton(
                            onClick = {
                                scope.launch {
                                    withContext(Dispatchers.IO) {
                                        repository.clearAccountRecords(effectiveAccountHash)
                                    }
                                    Toast.makeText(
                                        context,
                                        R.string.redeem_sync_account_cleared_toast,
                                        Toast.LENGTH_SHORT,
                                    ).show()
                                }
                            },
                            contentPadding = PaddingValues(horizontal = 8.dp, vertical = 2.dp),
                        ) {
                            Text(
                                text = stringResource(R.string.redeem_sync_account_clear_records),
                                style = MaterialTheme.typography.labelMedium,
                            )
                        }
                    }
                }
                Text(
                    text = stringResource(R.string.redeem_sync_account_privacy_hint),
                    style = MaterialTheme.typography.bodySmall,
                    color = MaterialTheme.colorScheme.onSurfaceVariant,
                )
                val currentBucketLabel = if (effectiveAccountHash == RedeemCodeSyncRepository.DEFAULT_ACCOUNT_HASH) {
                    stringResource(R.string.redeem_sync_account_default)
                } else {
                    effectiveAccountHash
                }
                Box(modifier = Modifier.fillMaxWidth()) {
                    Surface(
                        shape = RoundedCornerShape(MaaTheme.style.radii.inner),
                        color = MaterialTheme.colorScheme.surfaceContainerLow,
                        border = cardBorderOf(MaterialTheme.colorScheme, MaaTheme.style),
                        modifier = Modifier
                            .fillMaxWidth()
                            .clip(RoundedCornerShape(MaaTheme.style.radii.inner))
                            .clickable { accountMenuExpanded = true },
                    ) {
                        Row(
                            modifier = Modifier
                                .fillMaxWidth()
                                .padding(horizontal = 12.dp, vertical = 10.dp),
                            verticalAlignment = Alignment.CenterVertically,
                            horizontalArrangement = Arrangement.spacedBy(8.dp),
                        ) {
                            Column(modifier = Modifier.weight(1f)) {
                                Text(
                                    text = stringResource(R.string.redeem_ext_account_dropdown_label),
                                    style = MaterialTheme.typography.labelSmall,
                                    color = MaterialTheme.colorScheme.onSurfaceVariant,
                                )
                                Text(
                                    text = stringResource(
                                        R.string.redeem_ext_account_bucket_count_fmt,
                                        currentBucketLabel,
                                        activeRecords.size,
                                    ),
                                    style = MaterialTheme.typography.bodyMedium,
                                    fontWeight = FontWeight.Medium,
                                    color = MaterialTheme.colorScheme.onSurface,
                                    maxLines = 1,
                                    overflow = TextOverflow.Ellipsis,
                                )
                            }
                            Icon(
                                imageVector = Icons.Outlined.ArrowDropDown,
                                contentDescription = null,
                                tint = MaterialTheme.colorScheme.onSurfaceVariant,
                            )
                        }
                    }
                    DropdownMenu(
                        expanded = accountMenuExpanded,
                        onDismissRequest = { accountMenuExpanded = false },
                    ) {
                        snapshot.knownAccountHashes.forEach { bucket ->
                            val label = if (bucket == RedeemCodeSyncRepository.DEFAULT_ACCOUNT_HASH) {
                                stringResource(R.string.redeem_sync_account_default)
                            } else {
                                bucket
                            }
                            val bucketCount = snapshot.recordsFor(bucket).size
                            val selected = bucket == effectiveAccountHash
                            DropdownMenuItem(
                                text = {
                                    Text(
                                        text = stringResource(
                                            R.string.redeem_ext_account_bucket_count_fmt,
                                            label,
                                            bucketCount,
                                        ),
                                        fontWeight = if (selected) FontWeight.SemiBold else FontWeight.Normal,
                                    )
                                },
                                trailingIcon = if (selected) {
                                    {
                                        Icon(
                                            imageVector = Icons.Outlined.Check,
                                            contentDescription = null,
                                            tint = MaterialTheme.colorScheme.primary,
                                            modifier = Modifier.size(16.dp),
                                        )
                                    }
                                } else {
                                    null
                                },
                                onClick = {
                                    accountMenuExpanded = false
                                    scope.launch { appSettings.setRedeemSelectedAccountHash(bucket) }
                                },
                            )
                        }
                    }
                }
            }
        }

        // 自定义兑换码输入与即时交叉标重过滤
        item(key = "custom_cross_check") {
            Surface(
                shape = RoundedCornerShape(MaaTheme.style.radii.inner),
                color = MaterialTheme.colorScheme.surfaceContainerLow,
                border = cardBorderOf(MaterialTheme.colorScheme, MaaTheme.style),
                modifier = Modifier.fillMaxWidth(),
            ) {
                Column(
                    modifier = Modifier
                        .fillMaxWidth()
                        .padding(12.dp),
                    verticalArrangement = Arrangement.spacedBy(8.dp),
                ) {
                    Row(
                        modifier = Modifier.fillMaxWidth(),
                        verticalAlignment = Alignment.CenterVertically,
                        horizontalArrangement = Arrangement.SpaceBetween,
                    ) {
                        Text(
                            text = stringResource(R.string.redeem_ext_custom_section_title),
                            style = MaterialTheme.typography.labelLarge,
                            fontWeight = FontWeight.SemiBold,
                            color = MaterialTheme.colorScheme.onSurface,
                            modifier = Modifier.weight(1f),
                        )
                        if (customInputText.isNotBlank()) {
                            TextButton(
                                onClick = { customInputText = "" },
                                contentPadding = PaddingValues(horizontal = 6.dp, vertical = 2.dp),
                            ) {
                                Text(
                                    text = stringResource(R.string.redeem_ext_clear_input),
                                    style = MaterialTheme.typography.labelSmall,
                                )
                            }
                        }
                    }
                    OutlinedTextField(
                        value = customInputText,
                        onValueChange = { customInputText = it.take(1024) },
                        placeholder = { Text(stringResource(R.string.redeem_ext_custom_input_hint)) },
                        minLines = 2,
                        maxLines = 4,
                        trailingIcon = if (customInputText.isNotEmpty()) {
                            {
                                IconButton(onClick = { customInputText = "" }) {
                                    Icon(
                                        imageVector = Icons.Outlined.Clear,
                                        contentDescription = stringResource(R.string.redeem_ext_clear_input),
                                    )
                                }
                            }
                        } else {
                            null
                        },
                        modifier = Modifier.fillMaxWidth(),
                    )
                    if (crossCheckSummary.totalParsedCount > 0) {
                        Surface(
                            shape = RoundedCornerShape(8.dp),
                            color = if (crossCheckSummary.filteredOutCount > 0) {
                                MaaTheme.palette.warning.container
                            } else {
                                MaaTheme.palette.info.container
                            },
                            modifier = Modifier.fillMaxWidth(),
                        ) {
                            Text(
                                text = stringResource(
                                    R.string.redeem_ext_filter_summary_fmt,
                                    crossCheckSummary.totalParsedCount,
                                    crossCheckSummary.newCustomCodes.size,
                                    crossCheckSummary.filteredOutCount,
                                    crossCheckSummary.accountMatchedCount,
                                    crossCheckSummary.inOnlineCatalogCount + crossCheckSummary.inCatalogExpiredCount,
                                    crossCheckSummary.duplicateInInputCount + crossCheckSummary.invalidFormatCount,
                                ),
                                style = MaterialTheme.typography.bodySmall,
                                color = if (crossCheckSummary.filteredOutCount > 0) {
                                    MaaTheme.palette.warning.content
                                } else {
                                    MaaTheme.palette.info.content
                                },
                                modifier = Modifier.padding(horizontal = 10.dp, vertical = 6.dp),
                            )
                        }
                        FlowRow(
                            horizontalArrangement = Arrangement.spacedBy(6.dp),
                            verticalArrangement = Arrangement.spacedBy(6.dp),
                        ) {
                            crossCheckSummary.items.forEach { checkedItem ->
                                CrossCheckedCodePill(
                                    item = checkedItem,
                                    onRollback = if (checkedItem.isAlreadyHandledByAccount) {
                                        {
                                            scope.launch {
                                                withContext(Dispatchers.IO) {
                                                    RedeemCodeCrossChecker.rollbackSingleRecord(
                                                        repository = repository,
                                                        accountHash = effectiveAccountHash,
                                                        code = checkedItem.normalizedUpper,
                                                    )
                                                }
                                                Toast.makeText(
                                                    context,
                                                    context.getString(
                                                        R.string.redeem_ext_rollback_done_fmt,
                                                        checkedItem.normalizedUpper,
                                                    ),
                                                    Toast.LENGTH_SHORT,
                                                ).show()
                                            }
                                        }
                                    } else {
                                        null
                                    },
                                )
                            }
                        }
                    }
                    Row(
                        modifier = Modifier.fillMaxWidth(),
                        verticalAlignment = Alignment.CenterVertically,
                        horizontalArrangement = Arrangement.spacedBy(8.dp),
                    ) {
                        if (savedCustomCodes.isNotEmpty()) {
                            Text(
                                text = stringResource(
                                    R.string.redeem_ext_stored_custom_summary_fmt,
                                    savedCustomCodes.size,
                                ),
                                style = MaterialTheme.typography.labelSmall,
                                color = MaterialTheme.colorScheme.onSurfaceVariant,
                                modifier = Modifier.weight(1f),
                            )
                        } else {
                            Spacer(modifier = Modifier.weight(1f))
                        }
                        MaaButton(
                            enabled = !savingCustom && crossCheckSummary.newCustomCodes.isNotEmpty(),
                            onClick = {
                                val toSave = crossCheckSummary.newCustomCodes
                                if (toSave.isEmpty() || savingCustom) return@MaaButton
                                savingCustom = true
                                scope.launch {
                                    val resultObj = withContext(Dispatchers.IO) {
                                        val resp = redeemCodeStore.addCodes(toSave)
                                        val updatedList = RedeemCodeCrossChecker.parseCustomInputTokens(
                                            redeemCodeStore.rawCustomCsv(),
                                        )
                                        resp to updatedList
                                    }
                                    savingCustom = false
                                    savedCustomCodes = resultObj.second
                                    val added = resultObj.first["added_count"]?.jsonPrimitive?.intOrNull ?: 0
                                    val skipped = resultObj.first["skipped_duplicates"]?.jsonPrimitive?.intOrNull ?: 0
                                    if (added > 0) {
                                        customInputText = ""
                                    }
                                    Toast.makeText(
                                        context,
                                        context.getString(R.string.redeem_ext_saved_custom_toast_fmt, added, skipped),
                                        Toast.LENGTH_SHORT,
                                    ).show()
                                }
                            },
                        ) {
                            Text(
                                text = if (crossCheckSummary.newCustomCodes.isNotEmpty()) {
                                    stringResource(
                                        R.string.redeem_ext_save_custom_action_fmt,
                                        crossCheckSummary.newCustomCodes.size,
                                    )
                                } else {
                                    stringResource(R.string.redeem_ext_save_custom_empty)
                                },
                            )
                        }
                    }
                }
            }
        }

        // 其他历史自定义已兑码列表与单条回滚
        item(key = "history_custom_header") {
            Column(verticalArrangement = Arrangement.spacedBy(4.dp)) {
                Text(
                    text = stringResource(
                        R.string.redeem_ext_history_custom_title_fmt,
                        historicalCustomItems.size,
                    ),
                    style = MaterialTheme.typography.labelLarge,
                    fontWeight = FontWeight.SemiBold,
                    color = MaterialTheme.colorScheme.onSurface,
                )
                Text(
                    text = stringResource(R.string.redeem_ext_history_custom_desc),
                    style = MaterialTheme.typography.bodySmall,
                    color = MaterialTheme.colorScheme.onSurfaceVariant,
                )
            }
        }
        if (historicalCustomItems.isEmpty()) {
            item(key = "history_custom_empty") {
                Text(
                    text = stringResource(R.string.redeem_ext_history_custom_empty),
                    style = MaterialTheme.typography.bodySmall,
                    color = MaterialTheme.colorScheme.onSurfaceVariant,
                )
            }
        } else {
            items(historicalCustomItems, key = { "hist_${it.code}" }) { histItem ->
                HistoricalCustomRecordCard(
                    item = histItem,
                    onCopy = {
                        copyRedeemCodeToClipboard(context, histItem.code)
                        Toast.makeText(
                            context,
                            context.getString(R.string.redeem_sync_copied_toast, histItem.code),
                            Toast.LENGTH_SHORT,
                        ).show()
                    },
                    onRollback = {
                        scope.launch {
                            withContext(Dispatchers.IO) {
                                RedeemCodeCrossChecker.rollbackSingleRecord(
                                    repository = repository,
                                    accountHash = effectiveAccountHash,
                                    code = histItem.code,
                                )
                            }
                            Toast.makeText(
                                context,
                                context.getString(R.string.redeem_ext_rollback_done_fmt, histItem.code),
                                Toast.LENGTH_SHORT,
                            ).show()
                        }
                    },
                )
            }
        }

        // 筛选条
        item(key = "filters") {
            FlowRow(
                horizontalArrangement = Arrangement.spacedBy(8.dp),
                verticalArrangement = Arrangement.spacedBy(6.dp),
            ) {
                listOf(
                    RedeemFilterTab.PENDING to R.string.redeem_sync_filter_pending,
                    RedeemFilterTab.ALL to R.string.redeem_sync_filter_all,
                    RedeemFilterTab.DONE to R.string.redeem_sync_filter_done,
                    RedeemFilterTab.EXPIRED to R.string.redeem_sync_filter_expired,
                ).forEach { (tab, labelRes) ->
                    MaaChoiceChip(
                        label = stringResource(labelRes),
                        selected = activeFilter == tab,
                        onClick = { activeFilter = tab },
                    )
                }
            }
        }

        item(key = "divider") {
            HorizontalDivider(color = MaterialTheme.colorScheme.outlineVariant.copy(alpha = 0.5f))
        }

        // 兑换码列表
        if (filteredEntries.isEmpty()) {
            item(key = "empty") {
                Box(
                    modifier = Modifier
                        .fillMaxWidth()
                        .heightIn(min = 120.dp),
                    contentAlignment = Alignment.Center,
                ) {
                    Text(
                        text = stringResource(R.string.redeem_sync_empty_list),
                        style = MaterialTheme.typography.bodyMedium,
                        color = MaterialTheme.colorScheme.onSurfaceVariant,
                    )
                }
            }
        } else {
            items(filteredEntries, key = { it.code }) { entry ->
                val expired = RedeemCodeSyncRepository.isCodeExpired(entry, nowMs)
                val record = activeRecords[entry.code.uppercase(Locale.ROOT)]
                RedeemCodeItemCard(
                    entry = entry,
                    expired = expired,
                    record = record,
                    onCopy = {
                        copyRedeemCodeToClipboard(context, entry.code)
                        Toast.makeText(
                            context,
                            context.getString(R.string.redeem_sync_copied_toast, entry.code),
                            Toast.LENGTH_SHORT,
                        ).show()
                    },
                    onToggleStatus = {
                        scope.launch {
                            withContext(Dispatchers.IO) {
                                if (record == null) {
                                    repository.recordCodeOutcome(
                                        effectiveAccountHash,
                                        entry.code,
                                        RedeemCodeOutcome.REDEEMED,
                                    )
                                } else {
                                    repository.clearCodeRecord(effectiveAccountHash, entry.code)
                                }
                            }
                        }
                    },
                )
            }
        }
    }
}

@Composable
private fun RedeemCodeItemCard(
    entry: RedeemCodeEntry,
    expired: Boolean,
    record: RedeemCodeRecord?,
    onCopy: () -> Unit,
    onToggleStatus: () -> Unit,
) {
    val outcome = record?.outcomeOrNull()
    val badgeText = when {
        expired -> stringResource(R.string.redeem_sync_status_expired)
        outcome == RedeemCodeOutcome.REDEEMED -> stringResource(R.string.redeem_sync_status_redeemed)
        outcome == RedeemCodeOutcome.INVALID -> stringResource(R.string.redeem_sync_status_invalid)
        else -> stringResource(R.string.redeem_sync_status_pending)
    }
    val badgeTone = when {
        expired || outcome == RedeemCodeOutcome.INVALID -> MaaTheme.palette.neutral
        outcome == RedeemCodeOutcome.REDEEMED -> MaaTheme.palette.success
        else -> MaaTheme.palette.info
    }
    val shape = RoundedCornerShape(MaaTheme.style.radii.inner)

    Surface(
        shape = shape,
        color = MaterialTheme.colorScheme.surfaceContainerLow,
        border = BorderStroke(
            MaaDesignTokens.Separator.thickness,
            MaterialTheme.colorScheme.outlineVariant.copy(alpha = 0.6f),
        ),
        modifier = Modifier
            .fillMaxWidth()
            .clip(shape),
    ) {
        Column(
            modifier = Modifier
                .fillMaxWidth()
                .padding(12.dp),
            verticalArrangement = Arrangement.spacedBy(4.dp),
        ) {
            Row(
                modifier = Modifier.fillMaxWidth(),
                verticalAlignment = Alignment.CenterVertically,
                horizontalArrangement = Arrangement.spacedBy(8.dp),
            ) {
                Text(
                    text = entry.code,
                    style = MaterialTheme.typography.titleSmall.copy(fontFamily = FontFamily.Monospace),
                    fontWeight = FontWeight.SemiBold,
                    color = MaterialTheme.colorScheme.onSurface,
                    maxLines = 1,
                    overflow = TextOverflow.Ellipsis,
                    modifier = Modifier.weight(1f),
                )
                MaaToneBadge(text = badgeText, tone = badgeTone)
            }
            val rewardText = entry.reward.ifBlank { entry.allRewards }
            if (rewardText.isNotBlank()) {
                Text(
                    text = rewardText,
                    style = MaterialTheme.typography.bodySmall,
                    color = MaterialTheme.colorScheme.onSurfaceVariant,
                    maxLines = 2,
                    overflow = TextOverflow.Ellipsis,
                )
            }
            Row(
                modifier = Modifier.fillMaxWidth(),
                verticalAlignment = Alignment.CenterVertically,
                horizontalArrangement = Arrangement.SpaceBetween,
            ) {
                Text(
                    text = if (entry.expiresAt.isNotBlank()) {
                        stringResource(R.string.redeem_sync_expires_at_fmt, entry.expiresAt)
                    } else {
                        stringResource(R.string.redeem_sync_no_expiry)
                    },
                    style = MaterialTheme.typography.labelSmall,
                    color = MaterialTheme.colorScheme.onSurfaceVariant,
                    modifier = Modifier.weight(1f),
                )
                Row(horizontalArrangement = Arrangement.spacedBy(4.dp)) {
                    TextButton(
                        onClick = onCopy,
                        contentPadding = PaddingValues(horizontal = 8.dp, vertical = 2.dp),
                    ) {
                        Icon(
                            imageVector = Icons.Outlined.ContentCopy,
                            contentDescription = null,
                            modifier = Modifier.size(14.dp),
                        )
                        Spacer(Modifier.width(4.dp))
                        Text(
                            text = stringResource(R.string.redeem_sync_action_copy),
                            style = MaterialTheme.typography.labelMedium,
                        )
                    }
                    if (!expired || record != null) {
                        TextButton(
                            onClick = onToggleStatus,
                            contentPadding = PaddingValues(horizontal = 8.dp, vertical = 2.dp),
                        ) {
                            Text(
                                text = stringResource(
                                    if (record == null) R.string.redeem_sync_action_mark_redeemed
                                    else R.string.redeem_sync_action_reset_status,
                                ),
                                style = MaterialTheme.typography.labelMedium,
                            )
                        }
                    }
                }
            }
        }
    }
}

@Composable
private fun CrossCheckedCodePill(
    item: CrossCheckedCustomCode,
    onRollback: (() -> Unit)?,
) {
    val tagRes = when (item.status) {
        CustomCodeCrossStatus.NEW_READY -> R.string.redeem_ext_tag_ready
        CustomCodeCrossStatus.ALREADY_REDEEMED -> R.string.redeem_ext_tag_redeemed
        CustomCodeCrossStatus.ALREADY_INVALID -> R.string.redeem_ext_tag_invalid
        CustomCodeCrossStatus.IN_ONLINE_CATALOG -> R.string.redeem_ext_tag_in_catalog
        CustomCodeCrossStatus.IN_CATALOG_EXPIRED -> R.string.redeem_ext_tag_expired
        CustomCodeCrossStatus.DUPLICATE_IN_INPUT -> R.string.redeem_ext_tag_dup_input
        CustomCodeCrossStatus.INVALID_FORMAT -> R.string.redeem_ext_tag_bad_format
    }
    val tone = when (item.status) {
        CustomCodeCrossStatus.NEW_READY -> MaaTheme.palette.info
        CustomCodeCrossStatus.ALREADY_REDEEMED -> MaaTheme.palette.success
        CustomCodeCrossStatus.ALREADY_INVALID, CustomCodeCrossStatus.IN_CATALOG_EXPIRED -> MaaTheme.palette.neutral
        CustomCodeCrossStatus.IN_ONLINE_CATALOG, CustomCodeCrossStatus.DUPLICATE_IN_INPUT -> MaaTheme.palette.warning
        CustomCodeCrossStatus.INVALID_FORMAT -> MaaTone(
            content = MaterialTheme.colorScheme.onErrorContainer,
            container = MaterialTheme.colorScheme.errorContainer,
        )
    }
    Surface(
        shape = RoundedCornerShape(999.dp),
        color = tone.container,
        border = BorderStroke(MaaDesignTokens.Separator.thickness, tone.content.copy(alpha = 0.25f)),
    ) {
        Row(
            modifier = Modifier.padding(horizontal = 8.dp, vertical = 4.dp),
            verticalAlignment = Alignment.CenterVertically,
            horizontalArrangement = Arrangement.spacedBy(6.dp),
        ) {
            Text(
                text = item.rawToken,
                style = MaterialTheme.typography.labelSmall.copy(fontFamily = FontFamily.Monospace),
                fontWeight = FontWeight.SemiBold,
                color = tone.content,
            )
            Text(
                text = stringResource(tagRes),
                style = MaterialTheme.typography.labelSmall,
                color = tone.content.copy(alpha = 0.85f),
            )
            if (onRollback != null) {
                Icon(
                    imageVector = Icons.Outlined.Restore,
                    contentDescription = stringResource(R.string.redeem_ext_rollback_single),
                    tint = tone.content,
                    modifier = Modifier
                        .size(14.dp)
                        .clip(RoundedCornerShape(4.dp))
                        .clickable(onClick = onRollback),
                )
            }
        }
    }
}

@Composable
private fun HistoricalCustomRecordCard(
    item: CustomHistoryRecordItem,
    onCopy: () -> Unit,
    onRollback: () -> Unit,
) {
    val badgeText = when (item.outcome) {
        RedeemCodeOutcome.INVALID -> stringResource(R.string.redeem_sync_status_invalid)
        else -> stringResource(R.string.redeem_sync_status_redeemed)
    }
    val badgeTone = when (item.outcome) {
        RedeemCodeOutcome.INVALID -> MaaTheme.palette.neutral
        else -> MaaTheme.palette.success
    }
    val shape = RoundedCornerShape(MaaTheme.style.radii.inner)
    Surface(
        shape = shape,
        color = MaterialTheme.colorScheme.surfaceContainerLow,
        border = BorderStroke(
            MaaDesignTokens.Separator.thickness,
            MaterialTheme.colorScheme.outlineVariant.copy(alpha = 0.6f),
        ),
        modifier = Modifier
            .fillMaxWidth()
            .clip(shape),
    ) {
        Row(
            modifier = Modifier
                .fillMaxWidth()
                .padding(horizontal = 12.dp, vertical = 8.dp),
            verticalAlignment = Alignment.CenterVertically,
            horizontalArrangement = Arrangement.spacedBy(8.dp),
        ) {
            Text(
                text = item.code,
                style = MaterialTheme.typography.titleSmall.copy(fontFamily = FontFamily.Monospace),
                fontWeight = FontWeight.SemiBold,
                color = MaterialTheme.colorScheme.onSurface,
                maxLines = 1,
                overflow = TextOverflow.Ellipsis,
                modifier = Modifier.weight(1f),
            )
            MaaToneBadge(text = badgeText, tone = badgeTone)
            IconButton(
                onClick = onCopy,
                modifier = Modifier.size(32.dp),
            ) {
                Icon(
                    imageVector = Icons.Outlined.ContentCopy,
                    contentDescription = stringResource(R.string.redeem_sync_action_copy),
                    modifier = Modifier.size(16.dp),
                )
            }
            TextButton(
                onClick = onRollback,
                contentPadding = PaddingValues(horizontal = 8.dp, vertical = 2.dp),
            ) {
                Icon(
                    imageVector = Icons.Outlined.Restore,
                    contentDescription = null,
                    modifier = Modifier.size(14.dp),
                )
                Spacer(Modifier.width(4.dp))
                Text(
                    text = stringResource(R.string.redeem_ext_rollback_single),
                    style = MaterialTheme.typography.labelMedium,
                )
            }
        }
    }
}

@Composable
internal fun redeemSourceLabel(source: RedeemCatalogSource): String = stringResource(
    when (source) {
        RedeemCatalogSource.REMOTE -> R.string.redeem_sync_source_remote
        RedeemCatalogSource.CACHE -> R.string.redeem_sync_source_cache
        RedeemCatalogSource.BUNDLED -> R.string.redeem_sync_source_bundled
    },
)

private fun copyRedeemCodeToClipboard(context: Context, code: String) {
    val cm = context.getSystemService(Context.CLIPBOARD_SERVICE) as? ClipboardManager ?: return
    cm.setPrimaryClip(ClipData.newPlainText("redeem_code", code))
}
