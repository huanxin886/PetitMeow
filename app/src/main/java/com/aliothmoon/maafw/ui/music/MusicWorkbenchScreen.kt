package com.aliothmoon.maafw.ui.music

import android.content.ClipData
import android.content.ClipboardManager
import android.content.Context
import android.net.Uri
import android.provider.OpenableColumns
import androidx.activity.compose.rememberLauncherForActivityResult
import androidx.activity.result.contract.ActivityResultContracts
import androidx.annotation.StringRes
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
import androidx.compose.foundation.layout.height
import androidx.compose.foundation.layout.padding
import androidx.compose.foundation.layout.size
import androidx.compose.foundation.layout.width
import androidx.compose.foundation.lazy.LazyColumn
import androidx.compose.foundation.lazy.items
import androidx.compose.foundation.shape.RoundedCornerShape
import androidx.compose.foundation.text.KeyboardOptions
import androidx.compose.material.icons.Icons
import androidx.compose.material.icons.automirrored.filled.ArrowBack
import androidx.compose.material.icons.outlined.AudioFile
import androidx.compose.material.icons.outlined.CloudDownload
import androidx.compose.material.icons.outlined.ContentCopy
import androidx.compose.material.icons.outlined.DeleteOutline
import androidx.compose.material.icons.outlined.GraphicEq
import androidx.compose.material.icons.outlined.LibraryMusic
import androidx.compose.material.icons.outlined.MusicNote
import androidx.compose.material.icons.outlined.Pause
import androidx.compose.material.icons.outlined.PlayArrow
import androidx.compose.material.icons.outlined.Refresh
import androidx.compose.material.icons.outlined.Save
import androidx.compose.material.icons.outlined.Search
import androidx.compose.material.icons.outlined.Stop
import androidx.compose.material.icons.outlined.UploadFile
import androidx.compose.material.icons.outlined.WarningAmber
import androidx.compose.material3.CircularProgressIndicator
import androidx.compose.material3.ExperimentalMaterial3Api
import androidx.compose.material3.HorizontalDivider
import androidx.compose.material3.Icon
import androidx.compose.material3.IconButton
import androidx.compose.material3.LinearProgressIndicator
import androidx.compose.material3.MaterialTheme
import androidx.compose.material3.OutlinedTextField
import androidx.compose.material3.PrimaryScrollableTabRow
import androidx.compose.material3.Scaffold
import androidx.compose.material3.Slider
import androidx.compose.material3.SnackbarHost
import androidx.compose.material3.SnackbarHostState
import androidx.compose.material3.Surface
import androidx.compose.material3.Tab
import androidx.compose.material3.Text
import androidx.compose.material3.TextButton
import androidx.compose.material3.TopAppBar
import androidx.compose.runtime.Composable
import androidx.compose.runtime.DisposableEffect
import androidx.compose.runtime.LaunchedEffect
import androidx.compose.runtime.getValue
import androidx.compose.runtime.remember
import androidx.compose.runtime.rememberCoroutineScope
import androidx.compose.ui.Alignment
import androidx.compose.ui.Modifier
import androidx.compose.ui.platform.LocalContext
import androidx.compose.ui.res.stringResource
import androidx.compose.ui.text.font.FontFamily
import androidx.compose.ui.text.font.FontWeight
import androidx.compose.ui.text.input.KeyboardType
import androidx.compose.ui.text.style.TextOverflow
import androidx.compose.ui.unit.dp
import androidx.lifecycle.compose.collectAsStateWithLifecycle
import androidx.lifecycle.viewmodel.compose.viewModel
import com.aliothmoon.maafw.MaaDispatchers
import com.aliothmoon.maafw.R
import com.aliothmoon.maafw.music.BuguCatalogSource
import com.aliothmoon.maafw.music.BuguLibraryErrorCode
import com.aliothmoon.maafw.music.BuguSheetErrorCode
import com.aliothmoon.maafw.music.BuguSong
import com.aliothmoon.maafw.music.MidiAndAudioTranscriber
import com.aliothmoon.maafw.music.MusicInstrument
import com.aliothmoon.maafw.music.MusicKey
import com.aliothmoon.maafw.music.MusicTimelineBuilder
import com.aliothmoon.maafw.music.SavedMusicTemplate
import com.aliothmoon.maafw.music.SynthTimbre
import com.aliothmoon.maafw.music.TileId
import com.aliothmoon.maafw.music.TileSequenceMapper
import com.aliothmoon.maafw.theme.MaaDesignTokens
import com.aliothmoon.maafw.theme.MaaTheme
import com.aliothmoon.maafw.ui.components.MaaButton
import com.aliothmoon.maafw.ui.components.MaaCard
import com.aliothmoon.maafw.ui.components.MaaChoiceChip
import com.aliothmoon.maafw.ui.components.MaaEmptyState
import com.aliothmoon.maafw.ui.components.MaaOutlinedButton
import com.aliothmoon.maafw.util.HttpClientHelper
import java.io.ByteArrayOutputStream
import java.util.Locale
import kotlin.math.ceil
import kotlin.math.roundToInt
import kotlinx.coroutines.CancellationException
import kotlinx.coroutines.launch
import kotlinx.coroutines.withContext

/**
 * 自动音乐工作台二级页面（4 Tab：布谷小调曲库 / MIDI·音频扒谱 / 地砖与谱面模板 / 演奏与试听）。
 *
 * 导出 C++ `PetitMusicPlay` 时间轴 JSON 载荷并通过 [onLaunchMusicPlay] 交由主壳调度自动演奏任务。
 */
@OptIn(ExperimentalMaterial3Api::class)
@Composable
fun MusicWorkbenchScreen(
    onBack: () -> Unit,
    onLaunchMusicPlay: (planJson: String) -> Unit = {},
    modifier: Modifier = Modifier,
    httpClientHelper: HttpClientHelper? = null,
    viewModel: MusicWorkbenchViewModel? = null,
    snackbarHostState: SnackbarHostState = remember { SnackbarHostState() },
) {
    val context = LocalContext.current
    val scope = rememberCoroutineScope()
    val vm: MusicWorkbenchViewModel = viewModel ?: viewModel(
        factory = remember(context, httpClientHelper) {
            MusicWorkbenchViewModel.defaultFactory(
                context = context,
                httpClientHelper = httpClientHelper,
            )
        },
    )
    val state by vm.uiState.collectAsStateWithLifecycle()

    DisposableEffect(vm) {
        onDispose { vm.stopPreview() }
    }

    LaunchedEffect(state.notice?.token) {
        val notice = state.notice ?: return@LaunchedEffect
        snackbarHostState.currentSnackbarData?.dismiss()
        snackbarHostState.showSnackbar(context.getString(notice.messageRes))
        vm.consumeNotice()
    }

    val midiPicker = rememberLauncherForActivityResult(
        contract = ActivityResultContracts.OpenDocument(),
    ) { uri: Uri? ->
        if (uri == null) return@rememberLauncherForActivityResult
        scope.launch {
            val loaded = withContext(MaaDispatchers.IO) {
                readDocumentCapped(context, uri, MidiAndAudioTranscriber.MAX_MIDI_BYTES)
            }
            if (loaded == null) {
                vm.reportFileReadError()
            } else {
                vm.importMidiBytes(loaded.first, loaded.second)
            }
        }
    }

    val wavPicker = rememberLauncherForActivityResult(
        contract = ActivityResultContracts.OpenDocument(),
    ) { uri: Uri? ->
        if (uri == null) return@rememberLauncherForActivityResult
        scope.launch {
            val loaded = withContext(MaaDispatchers.IO) {
                readDocumentCapped(context, uri, MidiAndAudioTranscriber.MAX_WAV_BYTES)
            }
            if (loaded == null) {
                vm.reportFileReadError()
            } else {
                vm.importWavBytes(loaded.first, loaded.second)
            }
        }
    }

    Scaffold(
        modifier = modifier.fillMaxSize(),
        snackbarHost = { SnackbarHost(snackbarHostState) },
        topBar = {
            TopAppBar(
                title = { Text(text = stringResource(R.string.music_wb_title)) },
                navigationIcon = {
                    IconButton(onClick = {
                        vm.stopPreview()
                        onBack()
                    }) {
                        Icon(
                            imageVector = Icons.AutoMirrored.Filled.ArrowBack,
                            contentDescription = stringResource(R.string.music_wb_back),
                        )
                    }
                },
            )
        },
    ) { innerPadding ->
        Column(
            modifier = Modifier
                .fillMaxSize()
                .padding(innerPadding),
        ) {
            PrimaryScrollableTabRow(
                selectedTabIndex = state.activeTab.ordinal,
                edgePadding = MaaDesignTokens.Spacing.md,
            ) {
                MusicWorkbenchTab.entries.forEach { tab ->
                    Tab(
                        selected = state.activeTab == tab,
                        onClick = { vm.selectTab(tab) },
                        text = {
                            Text(
                                text = stringResource(tab.labelRes),
                                maxLines = 1,
                                overflow = TextOverflow.Ellipsis,
                            )
                        },
                    )
                }
            }

            when (state.activeTab) {
                MusicWorkbenchTab.BUGU_LIBRARY -> BuguLibraryTab(
                    state = state,
                    onFetch = { vm.fetchBuguCatalog(forceRefresh = false) },
                    onRefresh = { vm.fetchBuguCatalog(forceRefresh = true) },
                    onLoadSamples = { vm.loadBuiltInOfflineSamples() },
                    onSearchChange = vm::updateSearchQuery,
                    onInstrumentFilter = vm::updateInstrumentFilter,
                    onDifficultyFilter = vm::updateDifficultyFilter,
                    onClearFilters = vm::clearLibraryFilters,
                    onSelectSong = vm::selectBuguSong,
                )
                MusicWorkbenchTab.IMPORT_TRANSCRIBE -> ImportTranscribeTab(
                    state = state,
                    onPickMidi = { midiPicker.launch(arrayOf("audio/midi", "audio/x-midi", "application/octet-stream", "*/*")) },
                    onPickWav = { wavPicker.launch(arrayOf("audio/wav", "audio/x-wav", "audio/*", "*/*")) },
                    onSelectMidiPart = vm::selectMidiPart,
                    onSendToPlay = vm::sendTranscribedToPlay,
                    onSaveTemplate = vm::saveTranscribedAsTemplate,
                )
                MusicWorkbenchTab.TEMPLATES -> TemplatesAndTilesTab(
                    state = state,
                    onNameChange = vm::updateEditorName,
                    onBpmChange = vm::updateEditorBpmText,
                    onSheetChange = vm::updateEditorSheetText,
                    onAppendToken = vm::appendEditorToken,
                    onEditorInstrument = vm::updateEditorInstrument,
                    onApplySheet = vm::applyEditorSheetAndOpenPlay,
                    onSaveTemplate = vm::saveEditorAsTemplate,
                    onAnchorSelect = vm::updateAnchorMidi,
                    onLoadTemplate = vm::loadSavedTemplate,
                    onDeleteTemplate = vm::deleteSavedTemplate,
                )
                MusicWorkbenchTab.PLAY_AUDITION -> PlayAndAuditionTab(
                    state = state,
                    onSelectInstrument = vm::selectPlayInstrument,
                    onSelectTimbre = vm::selectSynthTimbre,
                    onLeadInChange = vm::updateLeadInMs,
                    onTogglePreview = vm::togglePreview,
                    onStopPreview = vm::stopPreview,
                    onSeekPreview = vm::seekPreview,
                    onCopyPlanJson = {
                        val json = vm.exportPlanJson() ?: return@PlayAndAuditionTab
                        val clipboard = context.getSystemService(Context.CLIPBOARD_SERVICE) as? ClipboardManager
                        clipboard?.setPrimaryClip(ClipData.newPlainText("PetitMusicPlay", json))
                        scope.launch {
                            snackbarHostState.currentSnackbarData?.dismiss()
                            snackbarHostState.showSnackbar(context.getString(R.string.music_wb_play_copied_toast))
                        }
                    },
                    onLaunchPlay = {
                        val json = vm.exportPlanJson() ?: return@PlayAndAuditionTab
                        vm.stopPreview()
                        onLaunchMusicPlay(json)
                    },
                )
            }
        }
    }
}

@OptIn(ExperimentalLayoutApi::class)
@Composable
private fun BuguLibraryTab(
    state: MusicWorkbenchUiState,
    onFetch: () -> Unit,
    onRefresh: () -> Unit,
    onLoadSamples: () -> Unit,
    onSearchChange: (String) -> Unit,
    onInstrumentFilter: (String?) -> Unit,
    onDifficultyFilter: (Int?) -> Unit,
    onClearFilters: () -> Unit,
    onSelectSong: (BuguSong) -> Unit,
) {
    LazyColumn(
        modifier = Modifier.fillMaxSize(),
        contentPadding = PaddingValues(MaaDesignTokens.Spacing.lg),
        verticalArrangement = Arrangement.spacedBy(MaaDesignTokens.Spacing.md),
    ) {
        item(key = "lib_header") {
            MaaCard(
                title = stringResource(R.string.music_wb_lib_card_title),
                leading = {
                    Icon(
                        imageVector = Icons.Outlined.LibraryMusic,
                        contentDescription = null,
                        tint = MaterialTheme.colorScheme.primary,
                    )
                },
            ) {
                Text(
                    text = stringResource(R.string.music_wb_lib_hint),
                    style = MaterialTheme.typography.bodySmall,
                    color = MaterialTheme.colorScheme.onSurfaceVariant,
                )
                FlowRow(
                    horizontalArrangement = Arrangement.spacedBy(MaaDesignTokens.Spacing.sm),
                    verticalArrangement = Arrangement.spacedBy(MaaDesignTokens.Spacing.sm),
                ) {
                    MaaButton(
                        onClick = if (state.catalogStatus == BuguCatalogUiStatus.READY) onRefresh else onFetch,
                        enabled = state.catalogStatus != BuguCatalogUiStatus.LOADING,
                    ) {
                        Icon(
                            imageVector = if (state.catalogStatus == BuguCatalogUiStatus.READY) {
                                Icons.Outlined.Refresh
                            } else {
                                Icons.Outlined.CloudDownload
                            },
                            contentDescription = null,
                            modifier = Modifier.size(MaaDesignTokens.IconSize.sm),
                        )
                        Spacer(Modifier.width(MaaDesignTokens.Spacing.xs))
                        Text(
                            text = stringResource(
                                if (state.catalogStatus == BuguCatalogUiStatus.READY) {
                                    R.string.music_wb_lib_refresh
                                } else {
                                    R.string.music_wb_lib_fetch
                                },
                            ),
                        )
                    }
                    MaaOutlinedButton(
                        onClick = onLoadSamples,
                        enabled = state.catalogStatus != BuguCatalogUiStatus.LOADING,
                    ) {
                        Text(text = stringResource(R.string.music_wb_lib_load_samples))
                    }
                }
            }
        }

        if (state.catalogStatus == BuguCatalogUiStatus.LOADING) {
            item(key = "lib_loading") {
                MaaCard {
                    Row(
                        verticalAlignment = Alignment.CenterVertically,
                        horizontalArrangement = Arrangement.spacedBy(MaaDesignTokens.Spacing.md),
                    ) {
                        CircularProgressIndicator(modifier = Modifier.size(20.dp), strokeWidth = 2.dp)
                        Text(
                            text = stringResource(R.string.music_wb_lib_loading),
                            style = MaterialTheme.typography.bodyMedium,
                        )
                    }
                }
            }
        }

        if (state.catalogError != null) {
            item(key = "lib_error") {
                WarningBanner(text = stringResource(mapLibraryErrorRes(state.catalogError)))
            }
        }

        if (state.catalogFallbackError != null) {
            item(key = "lib_fallback_warn") {
                WarningBanner(text = stringResource(mapLibraryErrorRes(state.catalogFallbackError)))
            }
        }

        if (state.songSelectionError != null) {
            item(key = "lib_sheet_err") {
                WarningBanner(text = stringResource(mapSheetErrorRes(state.songSelectionError)))
            }
        }

        if (state.allSongs.isNotEmpty()) {
            item(key = "lib_filters") {
                MaaCard {
                    OutlinedTextField(
                        value = state.searchQuery,
                        onValueChange = onSearchChange,
                        singleLine = true,
                        modifier = Modifier.fillMaxWidth(),
                        leadingIcon = {
                            Icon(imageVector = Icons.Outlined.Search, contentDescription = null)
                        },
                        placeholder = { Text(text = stringResource(R.string.music_wb_lib_search_hint)) },
                    )
                    FlowRow(
                        horizontalArrangement = Arrangement.spacedBy(MaaDesignTokens.Spacing.xs),
                        verticalArrangement = Arrangement.spacedBy(MaaDesignTokens.Spacing.xs),
                    ) {
                        MaaChoiceChip(
                            label = stringResource(R.string.music_wb_inst_all),
                            selected = state.instrumentFilter == null,
                            onClick = { onInstrumentFilter(null) },
                        )
                        MaaChoiceChip(
                            label = stringResource(R.string.music_wb_inst_recorder),
                            selected = state.instrumentFilter == MusicInstrument.RECORDER.id,
                            onClick = { onInstrumentFilter(MusicInstrument.RECORDER.id) },
                        )
                        MaaChoiceChip(
                            label = stringResource(R.string.music_wb_inst_guitar),
                            selected = state.instrumentFilter == MusicInstrument.GUITAR.id,
                            onClick = { onInstrumentFilter(MusicInstrument.GUITAR.id) },
                        )
                    }
                    FlowRow(
                        horizontalArrangement = Arrangement.spacedBy(MaaDesignTokens.Spacing.xs),
                        verticalArrangement = Arrangement.spacedBy(MaaDesignTokens.Spacing.xs),
                    ) {
                        MaaChoiceChip(
                            label = stringResource(R.string.music_wb_diff_all),
                            selected = state.difficultyFilter == null,
                            onClick = { onDifficultyFilter(null) },
                        )
                        listOf(
                            1 to R.string.music_wb_diff_1,
                            2 to R.string.music_wb_diff_2,
                            3 to R.string.music_wb_diff_3,
                        ).forEach { (diff, labelRes) ->
                            MaaChoiceChip(
                                label = stringResource(labelRes),
                                selected = state.difficultyFilter == diff,
                                onClick = { onDifficultyFilter(diff) },
                            )
                        }
                    }
                    Row(
                        modifier = Modifier.fillMaxWidth(),
                        verticalAlignment = Alignment.CenterVertically,
                        horizontalArrangement = Arrangement.SpaceBetween,
                    ) {
                        Text(
                            text = stringResource(
                                R.string.music_wb_lib_count_fmt,
                                state.filteredSongs.size,
                                state.allSongs.size,
                            ),
                            style = MaterialTheme.typography.labelMedium,
                            color = MaterialTheme.colorScheme.onSurfaceVariant,
                        )
                        state.catalogSource?.let { src ->
                            SmallBadge(text = stringResource(mapCatalogSourceRes(src)))
                        }
                    }
                }
            }

            if (state.filteredSongs.isEmpty()) {
                item(key = "lib_no_match") {
                    MaaEmptyState(
                        icon = Icons.Outlined.Search,
                        title = stringResource(R.string.music_wb_lib_empty_filter_title),
                        hint = stringResource(R.string.music_wb_lib_empty_filter_hint),
                        action = {
                            MaaOutlinedButton(onClick = onClearFilters) {
                                Text(text = stringResource(R.string.music_wb_lib_clear_filters))
                            }
                        },
                    )
                }
            } else {
                items(items = state.filteredSongs, key = { it.id }) { song ->
                    BuguSongRowCard(song = song, onSelect = { onSelectSong(song) })
                }
            }
        } else if (state.catalogStatus == BuguCatalogUiStatus.IDLE) {
            item(key = "lib_idle_empty") {
                MaaEmptyState(
                    icon = Icons.Outlined.LibraryMusic,
                    title = stringResource(R.string.music_wb_lib_empty_idle_title),
                    hint = stringResource(R.string.music_wb_lib_empty_idle_hint),
                )
            }
        }
    }
}

@OptIn(ExperimentalLayoutApi::class)
@Composable
private fun BuguSongRowCard(
    song: BuguSong,
    onSelect: () -> Unit,
) {
    MaaCard {
        Row(
            modifier = Modifier.fillMaxWidth(),
            verticalAlignment = Alignment.Top,
            horizontalArrangement = Arrangement.SpaceBetween,
        ) {
            Column(modifier = Modifier.weight(1f), verticalArrangement = Arrangement.spacedBy(4.dp)) {
                Text(
                    text = song.title,
                    style = MaterialTheme.typography.titleSmall,
                    fontWeight = FontWeight.SemiBold,
                    maxLines = 2,
                    overflow = TextOverflow.Ellipsis,
                )
                song.subtitle?.let { sub ->
                    Text(
                        text = sub,
                        style = MaterialTheme.typography.bodySmall,
                        color = MaterialTheme.colorScheme.onSurfaceVariant,
                        maxLines = 2,
                        overflow = TextOverflow.Ellipsis,
                    )
                }
                FlowRow(
                    horizontalArrangement = Arrangement.spacedBy(MaaDesignTokens.Spacing.xs),
                    verticalArrangement = Arrangement.spacedBy(MaaDesignTokens.Spacing.xs),
                ) {
                    SmallBadge(text = stringResource(mapInstrumentRes(song.resolvedInstrument())))
                    SmallBadge(text = stringResource(R.string.music_wb_lib_bpm_fmt, song.bpm.roundToInt()))
                    song.difficulty?.let { diff ->
                        SmallBadge(text = stringResource(mapDifficultyRes(diff)))
                    }
                    song.author?.let { author ->
                        Text(
                            text = stringResource(R.string.music_wb_lib_author_fmt, author),
                            style = MaterialTheme.typography.labelSmall,
                            color = MaterialTheme.colorScheme.onSurfaceVariant,
                        )
                    }
                }
            }
            Spacer(Modifier.width(MaaDesignTokens.Spacing.sm))
            MaaOutlinedButton(onClick = onSelect) {
                Text(text = stringResource(R.string.music_wb_lib_use_song))
            }
        }
    }
}

@OptIn(ExperimentalLayoutApi::class)
@Composable
private fun ImportTranscribeTab(
    state: MusicWorkbenchUiState,
    onPickMidi: () -> Unit,
    onPickWav: () -> Unit,
    onSelectMidiPart: (Int) -> Unit,
    onSendToPlay: () -> Unit,
    onSaveTemplate: () -> Unit,
) {
    val tr = state.transcribe
    LazyColumn(
        modifier = Modifier.fillMaxSize(),
        contentPadding = PaddingValues(MaaDesignTokens.Spacing.lg),
        verticalArrangement = Arrangement.spacedBy(MaaDesignTokens.Spacing.md),
    ) {
        item(key = "tr_picker") {
            MaaCard(
                title = stringResource(R.string.music_wb_tr_card_title),
                leading = {
                    Icon(
                        imageVector = Icons.Outlined.GraphicEq,
                        contentDescription = null,
                        tint = MaterialTheme.colorScheme.primary,
                    )
                },
            ) {
                Text(
                    text = stringResource(R.string.music_wb_tr_hint),
                    style = MaterialTheme.typography.bodySmall,
                    color = MaterialTheme.colorScheme.onSurfaceVariant,
                )
                FlowRow(
                    horizontalArrangement = Arrangement.spacedBy(MaaDesignTokens.Spacing.sm),
                    verticalArrangement = Arrangement.spacedBy(MaaDesignTokens.Spacing.sm),
                ) {
                    MaaButton(onClick = onPickMidi, enabled = !tr.busy) {
                        Icon(
                            imageVector = Icons.Outlined.UploadFile,
                            contentDescription = null,
                            modifier = Modifier.size(MaaDesignTokens.IconSize.sm),
                        )
                        Spacer(Modifier.width(MaaDesignTokens.Spacing.xs))
                        Text(text = stringResource(R.string.music_wb_tr_pick_midi))
                    }
                    MaaOutlinedButton(onClick = onPickWav, enabled = !tr.busy) {
                        Icon(
                            imageVector = Icons.Outlined.AudioFile,
                            contentDescription = null,
                            modifier = Modifier.size(MaaDesignTokens.IconSize.sm),
                        )
                        Spacer(Modifier.width(MaaDesignTokens.Spacing.xs))
                        Text(text = stringResource(R.string.music_wb_tr_pick_wav))
                    }
                }
            }
        }

        if (tr.busy) {
            item(key = "tr_busy") {
                MaaCard {
                    Row(
                        verticalAlignment = Alignment.CenterVertically,
                        horizontalArrangement = Arrangement.spacedBy(MaaDesignTokens.Spacing.md),
                    ) {
                        CircularProgressIndicator(modifier = Modifier.size(20.dp), strokeWidth = 2.dp)
                        Text(text = stringResource(R.string.music_wb_tr_busy))
                    }
                }
            }
        }

        if (tr.errorRes != null) {
            item(key = "tr_err") {
                WarningBanner(text = stringResource(tr.errorRes))
            }
        }

        if (tr.hasResult) {
            item(key = "tr_result") {
                MaaCard(title = stringResource(R.string.music_wb_tr_result_title)) {
                    Text(
                        text = stringResource(
                            R.string.music_wb_tr_summary_fmt,
                            tr.fileName.ifBlank { "audio" },
                            tr.activeBpm,
                            tr.activeNotes.size,
                            ceil(tr.activeDurationSeconds).toInt().coerceAtLeast(1),
                        ),
                        style = MaterialTheme.typography.bodyMedium,
                        fontWeight = FontWeight.Medium,
                    )

                    tr.midiResult?.let { midi ->
                        if (midi.parts.size > 1) {
                            Text(
                                text = stringResource(R.string.music_wb_tr_track_select),
                                style = MaterialTheme.typography.labelMedium,
                                color = MaterialTheme.colorScheme.onSurfaceVariant,
                            )
                            FlowRow(
                                horizontalArrangement = Arrangement.spacedBy(MaaDesignTokens.Spacing.xs),
                                verticalArrangement = Arrangement.spacedBy(MaaDesignTokens.Spacing.xs),
                            ) {
                                midi.parts.forEachIndexed { idx, part ->
                                    val baseLabel = stringResource(
                                        R.string.music_wb_tr_track_fmt,
                                        part.track,
                                        part.channel,
                                        part.notes.size,
                                    )
                                    val label = if (part.name.isNotBlank()) "${part.name} · $baseLabel" else baseLabel
                                    MaaChoiceChip(
                                        label = label,
                                        selected = idx == midi.selectedPartIndex,
                                        onClick = { onSelectMidiPart(idx) },
                                    )
                                }
                            }
                        }
                    }

                    Text(
                        text = stringResource(R.string.music_wb_tr_sheet_preview),
                        style = MaterialTheme.typography.labelMedium,
                        color = MaterialTheme.colorScheme.onSurfaceVariant,
                    )
                    Surface(
                        shape = RoundedCornerShape(MaaTheme.style.radii.inner),
                        color = MaterialTheme.colorScheme.surfaceVariant.copy(alpha = 0.45f),
                        modifier = Modifier.fillMaxWidth(),
                    ) {
                        Text(
                            text = tr.activeSheetText.take(600),
                            style = MaterialTheme.typography.bodySmall.copy(fontFamily = FontFamily.Monospace),
                            modifier = Modifier.padding(MaaDesignTokens.Spacing.md),
                            maxLines = 6,
                            overflow = TextOverflow.Ellipsis,
                        )
                    }

                    FlowRow(
                        horizontalArrangement = Arrangement.spacedBy(MaaDesignTokens.Spacing.sm),
                        verticalArrangement = Arrangement.spacedBy(MaaDesignTokens.Spacing.sm),
                    ) {
                        MaaButton(onClick = onSendToPlay) {
                            Icon(
                                imageVector = Icons.Outlined.PlayArrow,
                                contentDescription = null,
                                modifier = Modifier.size(MaaDesignTokens.IconSize.sm),
                            )
                            Spacer(Modifier.width(MaaDesignTokens.Spacing.xs))
                            Text(text = stringResource(R.string.music_wb_tr_send_to_play))
                        }
                        MaaOutlinedButton(onClick = onSaveTemplate) {
                            Icon(
                                imageVector = Icons.Outlined.Save,
                                contentDescription = null,
                                modifier = Modifier.size(MaaDesignTokens.IconSize.sm),
                            )
                            Spacer(Modifier.width(MaaDesignTokens.Spacing.xs))
                            Text(text = stringResource(R.string.music_wb_tr_save_template))
                        }
                    }
                }
            }
        }
    }
}

@OptIn(ExperimentalLayoutApi::class)
@Composable
private fun TemplatesAndTilesTab(
    state: MusicWorkbenchUiState,
    onNameChange: (String) -> Unit,
    onBpmChange: (String) -> Unit,
    onSheetChange: (String) -> Unit,
    onAppendToken: (String) -> Unit,
    onEditorInstrument: (MusicInstrument) -> Unit,
    onApplySheet: () -> Unit,
    onSaveTemplate: () -> Unit,
    onAnchorSelect: (Int?) -> Unit,
    onLoadTemplate: (SavedMusicTemplate) -> Unit,
    onDeleteTemplate: (String) -> Unit,
) {
    LazyColumn(
        modifier = Modifier.fillMaxSize(),
        contentPadding = PaddingValues(MaaDesignTokens.Spacing.lg),
        verticalArrangement = Arrangement.spacedBy(MaaDesignTokens.Spacing.md),
    ) {
        item(key = "tpl_editor") {
            MaaCard(title = stringResource(R.string.music_wb_tpl_editor_title)) {
                Row(
                    modifier = Modifier.fillMaxWidth(),
                    horizontalArrangement = Arrangement.spacedBy(MaaDesignTokens.Spacing.sm),
                ) {
                    OutlinedTextField(
                        value = state.editorName,
                        onValueChange = onNameChange,
                        singleLine = true,
                        label = { Text(text = stringResource(R.string.music_wb_tpl_name_label)) },
                        modifier = Modifier.weight(1f),
                    )
                    OutlinedTextField(
                        value = state.editorBpmText,
                        onValueChange = onBpmChange,
                        singleLine = true,
                        keyboardOptions = KeyboardOptions(keyboardType = KeyboardType.Number),
                        label = { Text(text = stringResource(R.string.music_wb_tpl_bpm_label)) },
                        modifier = Modifier.width(108.dp),
                    )
                }

                FlowRow(
                    horizontalArrangement = Arrangement.spacedBy(MaaDesignTokens.Spacing.xs),
                    verticalArrangement = Arrangement.spacedBy(MaaDesignTokens.Spacing.xs),
                ) {
                    listOf(MusicInstrument.RECORDER, MusicInstrument.GUITAR).forEach { inst ->
                        MaaChoiceChip(
                            label = stringResource(mapInstrumentRes(inst)),
                            selected = state.editorInstrument == inst,
                            onClick = { onEditorInstrument(inst) },
                        )
                    }
                }

                OutlinedTextField(
                    value = state.editorSheetText,
                    onValueChange = onSheetChange,
                    minLines = 3,
                    maxLines = 6,
                    textStyle = MaterialTheme.typography.bodyMedium.copy(fontFamily = FontFamily.Monospace),
                    label = { Text(text = stringResource(R.string.music_wb_tpl_sheet_label)) },
                    modifier = Modifier.fillMaxWidth(),
                )

                Text(
                    text = stringResource(R.string.music_wb_tpl_quick_keys),
                    style = MaterialTheme.typography.labelMedium,
                    color = MaterialTheme.colorScheme.onSurfaceVariant,
                )
                FlowRow(
                    horizontalArrangement = Arrangement.spacedBy(MaaDesignTokens.Spacing.xs),
                    verticalArrangement = Arrangement.spacedBy(MaaDesignTokens.Spacing.xs),
                ) {
                    MusicKey.ORDERED.forEach { key ->
                        MaaOutlinedButton(
                            onClick = { onAppendToken(key.symbol.toString()) },
                            contentPadding = PaddingValues(horizontal = 10.dp, vertical = 4.dp),
                        ) {
                            Text(text = "${key.symbol}/${key.solfege}", style = MaterialTheme.typography.labelMedium)
                        }
                    }
                    listOf("0", "-", "|", "(AD)").forEach { sym ->
                        MaaOutlinedButton(
                            onClick = { onAppendToken(sym) },
                            contentPadding = PaddingValues(horizontal = 10.dp, vertical = 4.dp),
                        ) {
                            Text(text = sym, style = MaterialTheme.typography.labelMedium)
                        }
                    }
                }

                state.editorError?.let { err ->
                    WarningBanner(text = stringResource(mapSheetErrorRes(err)))
                }

                FlowRow(
                    horizontalArrangement = Arrangement.spacedBy(MaaDesignTokens.Spacing.sm),
                    verticalArrangement = Arrangement.spacedBy(MaaDesignTokens.Spacing.sm),
                ) {
                    MaaButton(onClick = onApplySheet) {
                        Text(text = stringResource(R.string.music_wb_tpl_apply_sheet))
                    }
                    MaaOutlinedButton(onClick = onSaveTemplate) {
                        Icon(
                            imageVector = Icons.Outlined.Save,
                            contentDescription = null,
                            modifier = Modifier.size(MaaDesignTokens.IconSize.sm),
                        )
                        Spacer(Modifier.width(MaaDesignTokens.Spacing.xs))
                        Text(text = stringResource(R.string.music_wb_tpl_save_btn))
                    }
                }
            }
        }

        state.activePiece?.tileSequence?.let { seq ->
            item(key = "tpl_tiles") {
                MaaCard(title = stringResource(R.string.music_wb_tpl_tile_summary_title)) {
                    Text(
                        text = stringResource(
                            R.string.music_wb_tpl_stats_fmt,
                            seq.totalSteps,
                            seq.totalNotes,
                            seq.foldedCount,
                            seq.snappedCount,
                        ),
                        style = MaterialTheme.typography.bodySmall,
                        color = MaterialTheme.colorScheme.onSurfaceVariant,
                    )
                    FlowRow(
                        horizontalArrangement = Arrangement.spacedBy(MaaDesignTokens.Spacing.xs),
                        verticalArrangement = Arrangement.spacedBy(MaaDesignTokens.Spacing.xs),
                    ) {
                        MaaChoiceChip(
                            label = stringResource(R.string.music_wb_tpl_anchor_auto),
                            selected = state.selectedAnchorMidi == null,
                            onClick = { onAnchorSelect(null) },
                        )
                        listOf(48, 60, 62, 65, 67, 72).forEach { midi ->
                            MaaChoiceChip(
                                label = stringResource(
                                    R.string.music_wb_tpl_anchor_fmt,
                                    TileSequenceMapper.midiNoteName(midi),
                                ),
                                selected = state.selectedAnchorMidi == midi,
                                onClick = { onAnchorSelect(midi) },
                            )
                        }
                    }
                    FlowRow(
                        horizontalArrangement = Arrangement.spacedBy(MaaDesignTokens.Spacing.xs),
                        verticalArrangement = Arrangement.spacedBy(MaaDesignTokens.Spacing.xs),
                    ) {
                        TileId.entries.forEach { tile ->
                            val count = seq.counts[tile.id] ?: 0
                            SmallBadge(text = "${tile.label}(${tile.key.symbol}): $count")
                        }
                    }
                }
            }
        }

        item(key = "tpl_saved_header") {
            Text(
                text = stringResource(R.string.music_wb_tpl_saved_title),
                style = MaterialTheme.typography.titleMedium,
            )
        }

        if (state.savedTemplates.isEmpty()) {
            item(key = "tpl_empty") {
                MaaEmptyState(
                    icon = Icons.Outlined.MusicNote,
                    title = stringResource(R.string.music_wb_tpl_saved_empty_title),
                    hint = stringResource(R.string.music_wb_tpl_saved_empty_hint),
                )
            }
        } else {
            items(items = state.savedTemplates, key = { it.id }) { tpl ->
                SavedTemplateRowCard(
                    template = tpl,
                    onLoad = { onLoadTemplate(tpl) },
                    onDelete = { onDeleteTemplate(tpl.id) },
                )
            }
        }
    }
}

@Composable
private fun SavedTemplateRowCard(
    template: SavedMusicTemplate,
    onLoad: () -> Unit,
    onDelete: () -> Unit,
) {
    MaaCard {
        Row(
            modifier = Modifier.fillMaxWidth(),
            verticalAlignment = Alignment.CenterVertically,
            horizontalArrangement = Arrangement.SpaceBetween,
        ) {
            Column(modifier = Modifier.weight(1f), verticalArrangement = Arrangement.spacedBy(4.dp)) {
                Text(
                    text = template.name,
                    style = MaterialTheme.typography.titleSmall,
                    fontWeight = FontWeight.SemiBold,
                    maxLines = 1,
                    overflow = TextOverflow.Ellipsis,
                )
                Row(horizontalArrangement = Arrangement.spacedBy(MaaDesignTokens.Spacing.xs)) {
                    SmallBadge(text = stringResource(mapInstrumentRes(MusicInstrument.fromId(template.instrument))))
                    SmallBadge(text = stringResource(R.string.music_wb_lib_bpm_fmt, template.bpm))
                }
            }
            Row(verticalAlignment = Alignment.CenterVertically) {
                TextButton(onClick = onLoad) {
                    Text(text = stringResource(R.string.music_wb_tpl_load))
                }
                IconButton(onClick = onDelete) {
                    Icon(
                        imageVector = Icons.Outlined.DeleteOutline,
                        contentDescription = stringResource(R.string.music_wb_tpl_delete),
                    )
                }
            }
        }
    }
}

@OptIn(ExperimentalLayoutApi::class)
@Composable
private fun PlayAndAuditionTab(
    state: MusicWorkbenchUiState,
    onSelectInstrument: (MusicInstrument) -> Unit,
    onSelectTimbre: (SynthTimbre) -> Unit,
    onLeadInChange: (Int) -> Unit,
    onTogglePreview: () -> Unit,
    onStopPreview: () -> Unit,
    onSeekPreview: (Int) -> Unit,
    onCopyPlanJson: () -> Unit,
    onLaunchPlay: () -> Unit,
) {
    val piece = state.activePiece
    val plan = state.playbackPlan
    val synth = state.synthState

    if (piece == null || plan == null) {
        Box(
            modifier = Modifier
                .fillMaxSize()
                .padding(MaaDesignTokens.Spacing.xl),
            contentAlignment = Alignment.Center,
        ) {
            MaaEmptyState(
                icon = Icons.Outlined.MusicNote,
                title = stringResource(R.string.music_wb_play_empty_title),
                hint = stringResource(R.string.music_wb_play_empty_hint),
            )
        }
        return
    }

    LazyColumn(
        modifier = Modifier.fillMaxSize(),
        contentPadding = PaddingValues(MaaDesignTokens.Spacing.lg),
        verticalArrangement = Arrangement.spacedBy(MaaDesignTokens.Spacing.md),
    ) {
        item(key = "play_piece") {
            MaaCard(title = stringResource(R.string.music_wb_play_active_title)) {
                Text(
                    text = piece.title,
                    style = MaterialTheme.typography.titleMedium,
                    fontWeight = FontWeight.SemiBold,
                )
                Text(
                    text = stringResource(
                        R.string.music_wb_play_summary_fmt,
                        plan.payload.keys.size,
                        ceil(plan.totalDurationMs / 1000.0).toInt().coerceAtLeast(1),
                        plan.payload.leadInMs,
                    ),
                    style = MaterialTheme.typography.bodySmall,
                    color = MaterialTheme.colorScheme.onSurfaceVariant,
                )

                HorizontalDivider()

                Text(
                    text = stringResource(R.string.music_wb_play_instrument_label),
                    style = MaterialTheme.typography.labelMedium,
                    color = MaterialTheme.colorScheme.onSurfaceVariant,
                )
                FlowRow(
                    horizontalArrangement = Arrangement.spacedBy(MaaDesignTokens.Spacing.xs),
                    verticalArrangement = Arrangement.spacedBy(MaaDesignTokens.Spacing.xs),
                ) {
                    MusicInstrument.entries.forEach { inst ->
                        MaaChoiceChip(
                            label = stringResource(mapInstrumentRes(inst)),
                            selected = state.playInstrument == inst,
                            onClick = { onSelectInstrument(inst) },
                        )
                    }
                }

                Text(
                    text = stringResource(R.string.music_wb_play_leadin_fmt, state.leadInMs),
                    style = MaterialTheme.typography.labelMedium,
                    color = MaterialTheme.colorScheme.onSurfaceVariant,
                )
                Slider(
                    value = state.leadInMs.toFloat(),
                    onValueChange = { onLeadInChange((it / 100f).roundToInt() * 100) },
                    valueRange = 0f..MusicTimelineBuilder.MAX_LEAD_IN_MS.toFloat(),
                    steps = 49,
                )

                if (plan.tooLong || plan.tooManySteps) {
                    WarningBanner(text = stringResource(R.string.music_wb_play_warn_too_long))
                }
                if (plan.foldedHits > 0) {
                    Text(
                        text = stringResource(R.string.music_wb_play_warn_folded_fmt, plan.foldedHits),
                        style = MaterialTheme.typography.bodySmall,
                        color = MaterialTheme.colorScheme.onSurfaceVariant,
                    )
                }
                if (plan.skippedHits > 0) {
                    Text(
                        text = stringResource(R.string.music_wb_play_warn_skipped_fmt, plan.skippedHits),
                        style = MaterialTheme.typography.bodySmall,
                        color = MaterialTheme.colorScheme.onSurfaceVariant,
                    )
                }
            }
        }

        item(key = "play_audition") {
            MaaCard(title = stringResource(R.string.music_wb_play_audition_title)) {
                Text(
                    text = stringResource(R.string.music_wb_play_timbre_label),
                    style = MaterialTheme.typography.labelMedium,
                    color = MaterialTheme.colorScheme.onSurfaceVariant,
                )
                FlowRow(
                    horizontalArrangement = Arrangement.spacedBy(MaaDesignTokens.Spacing.xs),
                    verticalArrangement = Arrangement.spacedBy(MaaDesignTokens.Spacing.xs),
                ) {
                    SynthTimbre.entries.forEach { timbre ->
                        MaaChoiceChip(
                            label = stringResource(mapTimbreRes(timbre)),
                            selected = state.synthTimbre == timbre,
                            onClick = { onSelectTimbre(timbre) },
                        )
                    }
                }

                if (!synth.audioAvailable) {
                    WarningBanner(text = stringResource(R.string.music_wb_play_audio_unavailable))
                }

                LinearProgressIndicator(
                    progress = { synth.progress },
                    modifier = Modifier
                        .fillMaxWidth()
                        .height(6.dp),
                )

                Row(
                    modifier = Modifier.fillMaxWidth(),
                    verticalAlignment = Alignment.CenterVertically,
                    horizontalArrangement = Arrangement.SpaceBetween,
                ) {
                    Text(
                        text = "${formatDurationMs(synth.positionMs)} / ${formatDurationMs(plan.songMs)}",
                        style = MaterialTheme.typography.labelMedium,
                        fontFamily = FontFamily.Monospace,
                    )
                    synth.activeKey?.let { key ->
                        SmallBadge(text = stringResource(R.string.music_wb_play_active_key_fmt, key))
                    }
                }

                if (plan.songMs > 0) {
                    Slider(
                        value = synth.positionMs.coerceIn(0, plan.songMs).toFloat(),
                        onValueChange = { onSeekPreview(it.roundToInt()) },
                        valueRange = 0f..plan.songMs.toFloat(),
                        enabled = synth.audioAvailable,
                    )
                }

                Row(horizontalArrangement = Arrangement.spacedBy(MaaDesignTokens.Spacing.sm)) {
                    MaaButton(
                        onClick = onTogglePreview,
                        enabled = plan.isPlayable && synth.audioAvailable,
                    ) {
                        Icon(
                            imageVector = if (synth.isPlaying) Icons.Outlined.Pause else Icons.Outlined.PlayArrow,
                            contentDescription = null,
                            modifier = Modifier.size(MaaDesignTokens.IconSize.sm),
                        )
                        Spacer(Modifier.width(MaaDesignTokens.Spacing.xs))
                        Text(
                            text = stringResource(
                                when {
                                    synth.isPlaying -> R.string.music_wb_play_btn_pause
                                    synth.isPaused -> R.string.music_wb_play_btn_resume
                                    else -> R.string.music_wb_play_btn_preview
                                },
                            ),
                        )
                    }
                    MaaOutlinedButton(
                        onClick = onStopPreview,
                        enabled = synth.isPlaying || synth.isPaused || synth.positionMs > 0,
                    ) {
                        Icon(
                            imageVector = Icons.Outlined.Stop,
                            contentDescription = null,
                            modifier = Modifier.size(MaaDesignTokens.IconSize.sm),
                        )
                        Spacer(Modifier.width(MaaDesignTokens.Spacing.xs))
                        Text(text = stringResource(R.string.music_wb_play_btn_stop))
                    }
                }
            }
        }

        item(key = "play_launch") {
            MaaCard(title = stringResource(R.string.music_wb_play_launch_title)) {
                Text(
                    text = stringResource(R.string.music_wb_play_launch_hint),
                    style = MaterialTheme.typography.bodySmall,
                    color = MaterialTheme.colorScheme.onSurfaceVariant,
                )
                FlowRow(
                    horizontalArrangement = Arrangement.spacedBy(MaaDesignTokens.Spacing.sm),
                    verticalArrangement = Arrangement.spacedBy(MaaDesignTokens.Spacing.sm),
                ) {
                    MaaButton(
                        onClick = onLaunchPlay,
                        enabled = plan.isPlayable,
                    ) {
                        Icon(
                            imageVector = Icons.Outlined.PlayArrow,
                            contentDescription = null,
                            modifier = Modifier.size(MaaDesignTokens.IconSize.sm),
                        )
                        Spacer(Modifier.width(MaaDesignTokens.Spacing.xs))
                        Text(text = stringResource(R.string.music_wb_play_launch_btn))
                    }
                    MaaOutlinedButton(
                        onClick = onCopyPlanJson,
                        enabled = plan.isPlayable,
                    ) {
                        Icon(
                            imageVector = Icons.Outlined.ContentCopy,
                            contentDescription = null,
                            modifier = Modifier.size(MaaDesignTokens.IconSize.sm),
                        )
                        Spacer(Modifier.width(MaaDesignTokens.Spacing.xs))
                        Text(text = stringResource(R.string.music_wb_play_copy_json))
                    }
                }
            }
        }
    }
}

@Composable
private fun SmallBadge(text: String) {
    Surface(
        shape = RoundedCornerShape(MaaTheme.style.radii.inner),
        color = MaterialTheme.colorScheme.secondaryContainer,
    ) {
        Text(
            text = text,
            style = MaterialTheme.typography.labelSmall,
            color = MaterialTheme.colorScheme.onSecondaryContainer,
            modifier = Modifier.padding(horizontal = 8.dp, vertical = 3.dp),
        )
    }
}

@Composable
private fun WarningBanner(text: String) {
    Surface(
        shape = RoundedCornerShape(MaaTheme.style.radii.inner),
        color = MaterialTheme.colorScheme.errorContainer,
        modifier = Modifier.fillMaxWidth(),
    ) {
        Row(
            modifier = Modifier.padding(MaaDesignTokens.Spacing.md),
            verticalAlignment = Alignment.CenterVertically,
            horizontalArrangement = Arrangement.spacedBy(MaaDesignTokens.Spacing.sm),
        ) {
            Icon(
                imageVector = Icons.Outlined.WarningAmber,
                contentDescription = null,
                tint = MaterialTheme.colorScheme.onErrorContainer,
                modifier = Modifier.size(MaaDesignTokens.IconSize.sm),
            )
            Text(
                text = text,
                style = MaterialTheme.typography.bodySmall,
                color = MaterialTheme.colorScheme.onErrorContainer,
            )
        }
    }
}

private fun readDocumentCapped(
    context: Context,
    uri: Uri,
    maxBytes: Int,
): Pair<String, ByteArray>? = try {
    val resolver = context.contentResolver
    var displayName = uri.lastPathSegment?.substringAfterLast('/') ?: "imported"
    resolver.query(uri, arrayOf(OpenableColumns.DISPLAY_NAME), null, null, null)?.use { cursor ->
        if (cursor.moveToFirst()) {
            val idx = cursor.getColumnIndex(OpenableColumns.DISPLAY_NAME)
            if (idx >= 0) {
                cursor.getString(idx)?.takeIf { it.isNotBlank() }?.let { displayName = it }
            }
        }
    }
    resolver.openInputStream(uri)?.use { input ->
        val out = ByteArrayOutputStream()
        val buf = ByteArray(8192)
        var total = 0
        while (true) {
            val read = input.read(buf)
            if (read <= 0) break
            total += read
            if (total > maxBytes) return null
            out.write(buf, 0, read)
        }
        displayName to out.toByteArray()
    }
} catch (e: CancellationException) {
    throw e
} catch (_: Exception) {
    null
}

private fun formatDurationMs(ms: Int): String {
    val totalSec = (ms / 1000).coerceAtLeast(0)
    val min = totalSec / 60
    val sec = totalSec % 60
    return String.format(Locale.ROOT, "%d:%02d", min, sec)
}

@StringRes
private fun mapInstrumentRes(instrument: MusicInstrument): Int = when (instrument) {
    MusicInstrument.RECORDER -> R.string.music_wb_inst_recorder
    MusicInstrument.GUITAR -> R.string.music_wb_inst_guitar
    MusicInstrument.MARACAS -> R.string.music_wb_inst_maracas
    MusicInstrument.SNARE -> R.string.music_wb_inst_snare
}

@StringRes
private fun mapTimbreRes(timbre: SynthTimbre): Int = when (timbre) {
    SynthTimbre.RECORDER -> R.string.music_wb_inst_recorder
    SynthTimbre.GUITAR -> R.string.music_wb_inst_guitar
    SynthTimbre.SINE -> R.string.music_wb_timbre_sine
    SynthTimbre.MARACAS -> R.string.music_wb_inst_maracas
    SynthTimbre.SNARE -> R.string.music_wb_inst_snare
}

@StringRes
private fun mapDifficultyRes(difficulty: Int): Int = when (difficulty) {
    1 -> R.string.music_wb_diff_1
    2 -> R.string.music_wb_diff_2
    else -> R.string.music_wb_diff_3
}

@StringRes
private fun mapCatalogSourceRes(source: BuguCatalogSource): Int = when (source) {
    BuguCatalogSource.NETWORK -> R.string.music_wb_lib_source_network
    BuguCatalogSource.CACHE_FRESH -> R.string.music_wb_lib_source_cache
    BuguCatalogSource.CACHE_STALE_FALLBACK -> R.string.music_wb_lib_source_stale
    BuguCatalogSource.BUILT_IN_OFFLINE -> R.string.music_wb_lib_source_builtin
}

@StringRes
private fun mapLibraryErrorRes(code: BuguLibraryErrorCode): Int = when (code) {
    BuguLibraryErrorCode.REQUEST_FAILED -> R.string.music_wb_lib_err_network
    BuguLibraryErrorCode.HTTP_ERROR -> R.string.music_wb_lib_err_http
    BuguLibraryErrorCode.RESPONSE_TOO_LARGE -> R.string.music_wb_lib_err_too_large
    BuguLibraryErrorCode.INVALID_CATALOG -> R.string.music_wb_lib_err_invalid
    BuguLibraryErrorCode.EMPTY_CATALOG -> R.string.music_wb_lib_err_empty
    BuguLibraryErrorCode.UNTRUSTED_REDIRECT -> R.string.music_wb_lib_err_redirect
}

@StringRes
private fun mapSheetErrorRes(code: BuguSheetErrorCode): Int = when (code) {
    BuguSheetErrorCode.EMPTY -> R.string.music_wb_sheet_err_empty
    BuguSheetErrorCode.INVALID -> R.string.music_wb_sheet_err_invalid
    BuguSheetErrorCode.TOO_LONG -> R.string.music_wb_sheet_err_too_long
}
