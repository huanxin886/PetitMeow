package com.aliothmoon.maafw.ui.music

import android.content.Context
import androidx.annotation.StringRes
import androidx.lifecycle.ViewModel
import androidx.lifecycle.ViewModelProvider
import androidx.lifecycle.viewModelScope
import com.aliothmoon.maafw.MaaDispatchers
import com.aliothmoon.maafw.R
import com.aliothmoon.maafw.music.AudioTranscriptionResult
import com.aliothmoon.maafw.music.BuguCatalogFetchOutcome
import com.aliothmoon.maafw.music.BuguCatalogSource
import com.aliothmoon.maafw.music.BuguLibraryClient
import com.aliothmoon.maafw.music.BuguLibraryErrorCode
import com.aliothmoon.maafw.music.BuguSheetErrorCode
import com.aliothmoon.maafw.music.BuguSheetException
import com.aliothmoon.maafw.music.BuguSheetParser
import com.aliothmoon.maafw.music.BuguSong
import com.aliothmoon.maafw.music.MidiAndAudioTranscriber
import com.aliothmoon.maafw.music.MidiImportErrorCode
import com.aliothmoon.maafw.music.MidiImportException
import com.aliothmoon.maafw.music.MidiImportResult
import com.aliothmoon.maafw.music.MusicInstrument
import com.aliothmoon.maafw.music.MusicPlaybackPlan
import com.aliothmoon.maafw.music.MusicSynthPlayer
import com.aliothmoon.maafw.music.MusicTemplateStore
import com.aliothmoon.maafw.music.MusicTimelineBuilder
import com.aliothmoon.maafw.music.NoteEvent
import com.aliothmoon.maafw.music.SavedMusicTemplate
import com.aliothmoon.maafw.music.SynthPlaybackState
import com.aliothmoon.maafw.music.SynthTimbre
import com.aliothmoon.maafw.music.TileSequence
import com.aliothmoon.maafw.music.TileSequenceMapper
import com.aliothmoon.maafw.music.WavTranscribeErrorCode
import com.aliothmoon.maafw.music.WavTranscribeException
import com.aliothmoon.maafw.util.HttpClientHelper
import java.io.File
import java.util.Locale
import java.util.concurrent.TimeUnit
import java.util.concurrent.atomic.AtomicLong
import kotlinx.coroutines.CancellationException
import kotlinx.coroutines.CoroutineDispatcher
import kotlinx.coroutines.currentCoroutineContext
import kotlinx.coroutines.ensureActive
import kotlinx.coroutines.flow.MutableStateFlow
import kotlinx.coroutines.flow.StateFlow
import kotlinx.coroutines.flow.asStateFlow
import kotlinx.coroutines.flow.update
import kotlinx.coroutines.launch
import kotlinx.coroutines.withContext
import okhttp3.OkHttpClient
import org.koin.core.context.GlobalContext
import timber.log.Timber

/** 自动音乐工作台独立路由常量（供主壳挂接，零共享文件冲突）。 */
object MusicWorkbenchRoutes {
    const val MUSIC_WORKBENCH = "music_workbench"
}

/** 4 大功能页签：布谷小调曲库 / MIDI·音频扒谱 / 地砖与谱面模板 / 演奏与试听。 */
enum class MusicWorkbenchTab(@param:StringRes val labelRes: Int) {
    BUGU_LIBRARY(R.string.music_wb_tab_library),
    IMPORT_TRANSCRIBE(R.string.music_wb_tab_transcribe),
    TEMPLATES(R.string.music_wb_tab_templates),
    PLAY_AUDITION(R.string.music_wb_tab_play),
}

enum class BuguCatalogUiStatus {
    IDLE,
    LOADING,
    READY,
    ERROR,
}

/** 当前载入并准备试听或自动演奏的活跃曲目。 */
data class ActiveMusicPiece(
    val title: String,
    val bpm: Int,
    val notes: List<NoteEvent>,
    val sheetText: String,
    val anchorMidi: Int? = null,
    val tileSequence: TileSequence,
    val sourceTag: String,
)

/** 离线 MIDI / WAV 导入扒谱结果快照。 */
data class TranscribeUiState(
    val busy: Boolean = false,
    val fileName: String = "",
    val midiResult: MidiImportResult? = null,
    val wavResult: AudioTranscriptionResult? = null,
    @param:StringRes val errorRes: Int? = null,
) {
    val activeNotes: List<NoteEvent>
        get() = midiResult?.leadNotes ?: wavResult?.notes ?: emptyList()

    val activeBpm: Int
        get() = midiResult?.tempoBpm ?: wavResult?.estimatedBpm ?: 120

    val activeDurationSeconds: Double
        get() = midiResult?.durationSeconds ?: wavResult?.durationSeconds ?: 0.0

    val activeSheetText: String
        get() = midiResult?.sheetText ?: wavResult?.sheetText ?: ""

    val activeTileSequence: TileSequence?
        get() = midiResult?.tileSequence ?: wavResult?.tileSequence

    val hasResult: Boolean
        get() = midiResult != null || wavResult != null
}

/** 一次性 Snackbar 提示载荷。 */
data class MusicUiNotice(
    val token: Long,
    @param:StringRes val messageRes: Int,
)

data class MusicWorkbenchUiState(
    val activeTab: MusicWorkbenchTab = MusicWorkbenchTab.BUGU_LIBRARY,
    // Tab 1: 布谷小调曲库
    val catalogStatus: BuguCatalogUiStatus = BuguCatalogUiStatus.IDLE,
    val catalogSource: BuguCatalogSource? = null,
    val catalogCachedAtMs: Long? = null,
    val catalogError: BuguLibraryErrorCode? = null,
    val catalogFallbackError: BuguLibraryErrorCode? = null,
    val allSongs: List<BuguSong> = emptyList(),
    val filteredSongs: List<BuguSong> = emptyList(),
    val searchQuery: String = "",
    val instrumentFilter: String? = null,
    val difficultyFilter: Int? = null,
    val songSelectionError: BuguSheetErrorCode? = null,
    // Tab 2: MIDI / WAV 扒谱
    val transcribe: TranscribeUiState = TranscribeUiState(),
    // Tab 3: 地砖与谱面模板
    val editorName: String = "My Melody",
    val editorBpmText: String = "120",
    val editorSheetText: String = "A S D F | J K L 0",
    val editorInstrument: MusicInstrument = MusicInstrument.RECORDER,
    val editorError: BuguSheetErrorCode? = null,
    val selectedAnchorMidi: Int? = null,
    val savedTemplates: List<SavedMusicTemplate> = emptyList(),
    // Tab 4: 演奏与试听
    val activePiece: ActiveMusicPiece? = null,
    val playInstrument: MusicInstrument = MusicInstrument.RECORDER,
    val synthTimbre: SynthTimbre = SynthTimbre.RECORDER,
    val leadInMs: Int = MusicTimelineBuilder.DEFAULT_LEAD_IN_MS,
    val playbackPlan: MusicPlaybackPlan? = null,
    val synthState: SynthPlaybackState = SynthPlaybackState(),
    val notice: MusicUiNotice? = null,
)

/**
 * 自动音乐工作台 ViewModel。
 *
 * 严格遵守零冷启联网：初始化仅离线载入本地磁盘缓存与模板，只有用户手动点击拉取/刷新时才发 HTTP 请求。
 */
class MusicWorkbenchViewModel(
    private val libraryClient: BuguLibraryClient,
    private val templateStore: MusicTemplateStore,
    private val synthPlayer: MusicSynthPlayer,
    private val ioDispatcher: CoroutineDispatcher = MaaDispatchers.IO,
    private val defaultDispatcher: CoroutineDispatcher = MaaDispatchers.Default,
) : ViewModel() {

    private val _uiState = MutableStateFlow(MusicWorkbenchUiState(synthState = synthPlayer.state.value))
    val uiState: StateFlow<MusicWorkbenchUiState> = _uiState.asStateFlow()

    private var noticeSeq: Long = 0L
    // 单调递增请求序号：防止慢速大谱解析 / 主音重映射 / 声部切换的旧结果覆盖用户较新的选择
    private val pieceMutationSeq = AtomicLong(0L)
    private val midiPartSeq = AtomicLong(0L)

    init {
        viewModelScope.launch {
            synthPlayer.state.collect { synth ->
                _uiState.update { it.copy(synthState = synth) }
            }
        }
        // 仅离线载入本地模板与磁盘缓存，绝不发任何冷启网络请求
        viewModelScope.launch {
            val templates = withContext(ioDispatcher) { templateStore.loadAll() }
            val cached = libraryClient.loadCachedOnly()
            _uiState.update { prev ->
                val songs = cached?.catalog?.songs ?: prev.allSongs
                prev.copy(
                    savedTemplates = templates,
                    allSongs = songs,
                    filteredSongs = applySongFilters(
                        songs = songs,
                        query = prev.searchQuery,
                        instrument = prev.instrumentFilter,
                        difficulty = prev.difficultyFilter,
                    ),
                    catalogStatus = if (cached != null) BuguCatalogUiStatus.READY else BuguCatalogUiStatus.IDLE,
                    catalogSource = cached?.source,
                    catalogCachedAtMs = cached?.cachedAtEpochMs,
                )
            }
        }
    }

    fun selectTab(tab: MusicWorkbenchTab) {
        _uiState.update { it.copy(activeTab = tab) }
    }

    fun consumeNotice() {
        _uiState.update { it.copy(notice = null) }
    }

    // ---- Tab 1: 布谷小调曲库（按需联网） ----

    fun fetchBuguCatalog(forceRefresh: Boolean = false) {
        if (_uiState.value.catalogStatus == BuguCatalogUiStatus.LOADING) return
        _uiState.update {
            it.copy(
                catalogStatus = BuguCatalogUiStatus.LOADING,
                catalogError = null,
                catalogFallbackError = null,
            )
        }
        viewModelScope.launch {
            when (val outcome = libraryClient.fetchCatalog(forceRefresh = forceRefresh)) {
                is BuguCatalogFetchOutcome.Success -> {
                    val res = outcome.result
                    _uiState.update { prev ->
                        prev.copy(
                            catalogStatus = BuguCatalogUiStatus.READY,
                            catalogSource = res.source,
                            catalogCachedAtMs = res.cachedAtEpochMs,
                            catalogError = null,
                            catalogFallbackError = res.fallbackError,
                            allSongs = res.catalog.songs,
                            filteredSongs = applySongFilters(
                                songs = res.catalog.songs,
                                query = prev.searchQuery,
                                instrument = prev.instrumentFilter,
                                difficulty = prev.difficultyFilter,
                            ),
                        )
                    }
                }
                is BuguCatalogFetchOutcome.Failure -> {
                    _uiState.update { prev ->
                        prev.copy(
                            catalogStatus = BuguCatalogUiStatus.ERROR,
                            catalogError = outcome.code,
                        )
                    }
                }
            }
        }
    }

    fun loadBuiltInOfflineSamples() {
        val sampleCatalog = BuguLibraryClient.builtInSampleCatalog()
        _uiState.update { prev ->
            prev.copy(
                catalogStatus = BuguCatalogUiStatus.READY,
                catalogSource = BuguCatalogSource.BUILT_IN_OFFLINE,
                catalogError = null,
                catalogFallbackError = null,
                allSongs = sampleCatalog.songs,
                filteredSongs = applySongFilters(
                    songs = sampleCatalog.songs,
                    query = prev.searchQuery,
                    instrument = prev.instrumentFilter,
                    difficulty = prev.difficultyFilter,
                ),
            )
        }
    }

    fun updateSearchQuery(query: String) {
        _uiState.update { prev ->
            prev.copy(
                searchQuery = query,
                filteredSongs = applySongFilters(prev.allSongs, query, prev.instrumentFilter, prev.difficultyFilter),
            )
        }
    }

    fun updateInstrumentFilter(instrument: String?) {
        _uiState.update { prev ->
            prev.copy(
                instrumentFilter = instrument,
                filteredSongs = applySongFilters(prev.allSongs, prev.searchQuery, instrument, prev.difficultyFilter),
            )
        }
    }

    fun updateDifficultyFilter(difficulty: Int?) {
        _uiState.update { prev ->
            prev.copy(
                difficultyFilter = difficulty,
                filteredSongs = applySongFilters(prev.allSongs, prev.searchQuery, prev.instrumentFilter, difficulty),
            )
        }
    }

    fun clearLibraryFilters() {
        _uiState.update { prev ->
            prev.copy(
                searchQuery = "",
                instrumentFilter = null,
                difficultyFilter = null,
                filteredSongs = prev.allSongs,
            )
        }
    }

    fun selectBuguSong(song: BuguSong) {
        synthPlayer.stop()
        val reqSeq = pieceMutationSeq.incrementAndGet()
        val leadInMs = _uiState.value.leadInMs
        viewModelScope.launch {
            try {
                val computed = withContext(defaultDispatcher) {
                    val parsed = BuguSheetParser.parse(song.sheet, song.bpm)
                    val inst = song.resolvedInstrument()
                    val seq = TileSequenceMapper.buildTileSequence(parsed.notes)
                        ?: throw BuguSheetException(BuguSheetErrorCode.EMPTY, "Unable to build tile sequence")
                    val bpmInt = song.bpm.toInt().coerceIn(20, 400)
                    val piece = ActiveMusicPiece(
                        title = song.title,
                        bpm = bpmInt,
                        notes = parsed.notes,
                        sheetText = song.sheet,
                        anchorMidi = null,
                        tileSequence = seq,
                        sourceTag = "bugu",
                    )
                    val plan = MusicTimelineBuilder.buildFromTileSequence(
                        sequence = piece.tileSequence,
                        bpm = piece.bpm,
                        instrument = inst,
                        leadInMs = leadInMs,
                    )
                    Triple(piece, inst, plan)
                }
                if (reqSeq != pieceMutationSeq.get()) return@launch
                val (piece, inst, plan) = computed
                _uiState.update { prev ->
                    val effectivePlan = if (prev.leadInMs == leadInMs) {
                        plan
                    } else {
                        MusicTimelineBuilder.buildFromTileSequence(
                            sequence = piece.tileSequence,
                            bpm = piece.bpm,
                            instrument = inst,
                            leadInMs = prev.leadInMs,
                        )
                    }
                    prev.copy(
                        activePiece = piece,
                        playInstrument = inst,
                        synthTimbre = SynthTimbre.fromInstrument(inst),
                        playbackPlan = effectivePlan,
                        activeTab = MusicWorkbenchTab.PLAY_AUDITION,
                        songSelectionError = null,
                        editorName = song.title.take(MusicTemplateStore.MAX_NAME_LENGTH),
                        editorBpmText = piece.bpm.toString(),
                        editorSheetText = song.sheet,
                        editorInstrument = inst,
                        editorError = null,
                        selectedAnchorMidi = null,
                    )
                }
            } catch (e: CancellationException) {
                throw e
            } catch (e: BuguSheetException) {
                if (reqSeq != pieceMutationSeq.get()) return@launch
                Timber.w(e, "Failed to parse Bugu song sheet id=%s", song.id)
                _uiState.update { it.copy(songSelectionError = e.code) }
            }
        }
    }

    // ---- Tab 2: MIDI / WAV 离线扒谱 ----

    fun importMidiBytes(fileName: String, bytes: ByteArray) {
        synthPlayer.stop()
        midiPartSeq.incrementAndGet()
        _uiState.update { it.copy(transcribe = TranscribeUiState(busy = true, fileName = fileName)) }
        viewModelScope.launch {
            try {
                val result = withContext(defaultDispatcher) {
                    MidiAndAudioTranscriber.parseMidi(bytes)
                }
                _uiState.update {
                    it.copy(
                        transcribe = TranscribeUiState(
                            busy = false,
                            fileName = fileName,
                            midiResult = result,
                        ),
                    )
                }
            } catch (e: CancellationException) {
                throw e
            } catch (e: MidiImportException) {
                _uiState.update {
                    it.copy(
                        transcribe = TranscribeUiState(
                            busy = false,
                            fileName = fileName,
                            errorRes = mapMidiErrorRes(e.code),
                        ),
                    )
                }
            } catch (e: Exception) {
                Timber.w(e, "MIDI import unexpected error")
                _uiState.update {
                    it.copy(
                        transcribe = TranscribeUiState(
                            busy = false,
                            fileName = fileName,
                            errorRes = R.string.music_wb_tr_err_midi_invalid,
                        ),
                    )
                }
            }
        }
    }

    fun importWavBytes(fileName: String, bytes: ByteArray) {
        synthPlayer.stop()
        midiPartSeq.incrementAndGet()
        _uiState.update { it.copy(transcribe = TranscribeUiState(busy = true, fileName = fileName)) }
        viewModelScope.launch {
            try {
                val result = withContext(defaultDispatcher) {
                    val coroutineCtx = currentCoroutineContext()
                    MidiAndAudioTranscriber.transcribeWav(
                        bytes = bytes,
                        onCheckCancelled = { coroutineCtx.ensureActive() },
                    )
                }
                _uiState.update {
                    it.copy(
                        transcribe = TranscribeUiState(
                            busy = false,
                            fileName = fileName,
                            wavResult = result,
                        ),
                    )
                }
            } catch (e: CancellationException) {
                throw e
            } catch (e: WavTranscribeException) {
                _uiState.update {
                    it.copy(
                        transcribe = TranscribeUiState(
                            busy = false,
                            fileName = fileName,
                            errorRes = mapWavErrorRes(e.code),
                        ),
                    )
                }
            } catch (e: Exception) {
                Timber.w(e, "WAV transcription unexpected error")
                _uiState.update {
                    it.copy(
                        transcribe = TranscribeUiState(
                            busy = false,
                            fileName = fileName,
                            errorRes = R.string.music_wb_tr_err_wav_invalid,
                        ),
                    )
                }
            }
        }
    }

    fun reportFileReadError() {
        _uiState.update {
            it.copy(transcribe = it.transcribe.copy(busy = false, errorRes = R.string.music_wb_tr_err_read))
        }
    }

    fun selectMidiPart(partIndex: Int) {
        val current = _uiState.value.transcribe.midiResult ?: return
        val reqSeq = midiPartSeq.incrementAndGet()
        viewModelScope.launch {
            val updated = withContext(defaultDispatcher) {
                MidiAndAudioTranscriber.selectMidiPart(current, partIndex)
            }
            if (reqSeq != midiPartSeq.get()) return@launch
            _uiState.update { prev ->
                // 核对当前仍对应同一份 MIDI 结果快照，防止切换过程中已重新导入新文件
                if (prev.transcribe.midiResult !== current) {
                    prev
                } else {
                    prev.copy(transcribe = prev.transcribe.copy(midiResult = updated))
                }
            }
        }
    }

    fun sendTranscribedToPlay() {
        val tr = _uiState.value.transcribe
        val seq = tr.activeTileSequence ?: return
        val notes = tr.activeNotes
        if (notes.isEmpty()) return
        val stem = tr.fileName.substringBeforeLast('.').ifBlank { "Transcribed" }
        val piece = ActiveMusicPiece(
            title = stem.take(MusicTemplateStore.MAX_NAME_LENGTH),
            bpm = tr.activeBpm,
            notes = notes,
            sheetText = tr.activeSheetText,
            anchorMidi = null,
            tileSequence = seq,
            sourceTag = if (tr.midiResult != null) "midi" else "wav",
        )
        applyActivePiece(piece = piece, preferredInstrument = MusicInstrument.RECORDER, switchToPlayTab = true)
        _uiState.update {
            it.copy(
                editorName = piece.title,
                editorBpmText = piece.bpm.toString(),
                editorSheetText = piece.sheetText,
                editorInstrument = MusicInstrument.RECORDER,
                editorError = null,
                selectedAnchorMidi = null,
            )
        }
    }

    fun saveTranscribedAsTemplate() {
        val tr = _uiState.value.transcribe
        val notes = tr.activeNotes
        if (notes.isEmpty()) return
        val rawName = tr.fileName.ifBlank { "Transcribed" }
        val bpm = tr.activeBpm
        val sheet = tr.activeSheetText
        val source = if (tr.midiResult != null) "midi" else "wav"
        viewModelScope.launch {
            val saved = withContext(ioDispatcher) {
                templateStore.createFromNotes(
                    rawName = rawName,
                    notes = notes,
                    bpm = bpm,
                    instrument = MusicInstrument.RECORDER,
                    sheet = sheet,
                    sourceLabel = source,
                )
            }
            if (saved.isSuccess) {
                val all = withContext(ioDispatcher) { templateStore.loadAll() }
                _uiState.update { it.copy(savedTemplates = all) }
                postNotice(R.string.music_wb_tpl_saved_toast)
            }
        }
    }

    // ---- Tab 3: 地砖与谱面模板 ----

    fun updateEditorName(name: String) {
        _uiState.update { it.copy(editorName = name.take(MusicTemplateStore.MAX_NAME_LENGTH)) }
    }

    fun updateEditorBpmText(text: String) {
        val filtered = text.filter { it.isDigit() }.take(3)
        _uiState.update { it.copy(editorBpmText = filtered, editorError = null) }
    }

    fun updateEditorSheetText(text: String) {
        _uiState.update { it.copy(editorSheetText = text, editorError = null) }
    }

    fun appendEditorToken(token: String) {
        _uiState.update { prev ->
            val current = prev.editorSheetText
            val sep = if (current.isEmpty() || current.endsWith(' ') || current.endsWith('\n')) "" else " "
            prev.copy(editorSheetText = current + sep + token, editorError = null)
        }
    }

    fun updateEditorInstrument(instrument: MusicInstrument) {
        _uiState.update { it.copy(editorInstrument = instrument) }
    }

    fun updateAnchorMidi(anchorMidi: Int?) {
        val snapshot = _uiState.value
        val current = snapshot.activePiece
        _uiState.update { it.copy(selectedAnchorMidi = anchorMidi) }
        if (current == null) return

        val reqSeq = pieceMutationSeq.incrementAndGet()
        val instrument = snapshot.playInstrument
        val leadInMs = snapshot.leadInMs
        viewModelScope.launch {
            val computed = withContext(defaultDispatcher) {
                val seq = TileSequenceMapper.buildTileSequence(current.notes, anchorMidi = anchorMidi)
                    ?: return@withContext null
                val updatedPiece = current.copy(anchorMidi = anchorMidi, tileSequence = seq)
                val plan = MusicTimelineBuilder.buildFromTileSequence(
                    sequence = updatedPiece.tileSequence,
                    bpm = updatedPiece.bpm,
                    instrument = instrument,
                    leadInMs = leadInMs,
                )
                updatedPiece to plan
            } ?: return@launch

            if (reqSeq != pieceMutationSeq.get()) return@launch
            val (updatedPiece, plan) = computed
            _uiState.update { prev ->
                val effectivePlan = if (prev.playInstrument == instrument && prev.leadInMs == leadInMs) {
                    plan
                } else {
                    MusicTimelineBuilder.buildFromTileSequence(
                        sequence = updatedPiece.tileSequence,
                        bpm = updatedPiece.bpm,
                        instrument = prev.playInstrument,
                        leadInMs = prev.leadInMs,
                    )
                }
                prev.copy(
                    activePiece = updatedPiece,
                    synthTimbre = SynthTimbre.fromInstrument(prev.playInstrument),
                    playbackPlan = effectivePlan,
                )
            }
        }
    }

    fun applyEditorSheetAndOpenPlay() {
        synthPlayer.stop()
        val state = _uiState.value
        val bpm = state.editorBpmText.toIntOrNull()?.toDouble() ?: -1.0
        try {
            val parsed = BuguSheetParser.parse(state.editorSheetText, bpm)
            val seq = TileSequenceMapper.buildTileSequence(parsed.notes, anchorMidi = state.selectedAnchorMidi)
                ?: throw BuguSheetException(BuguSheetErrorCode.EMPTY, "Empty tile sequence")
            val piece = ActiveMusicPiece(
                title = state.editorName.trim().ifEmpty { "Custom Sheet" },
                bpm = bpm.toInt().coerceIn(20, 400),
                notes = parsed.notes,
                sheetText = state.editorSheetText.trim(),
                anchorMidi = state.selectedAnchorMidi,
                tileSequence = seq,
                sourceTag = "sheet",
            )
            applyActivePiece(piece = piece, preferredInstrument = state.editorInstrument, switchToPlayTab = true)
            _uiState.update { it.copy(editorError = null) }
        } catch (e: BuguSheetException) {
            _uiState.update { it.copy(editorError = e.code) }
        }
    }

    fun saveEditorAsTemplate() {
        val state = _uiState.value
        val bpm = state.editorBpmText.toIntOrNull() ?: 120
        val sheet = state.editorSheetText
        val name = state.editorName.trim().ifEmpty { "Custom Sheet" }
        val inst = state.editorInstrument
        val anchor = state.selectedAnchorMidi
        viewModelScope.launch {
            val created = withContext(ioDispatcher) {
                templateStore.createFromSheet(
                    rawName = name,
                    sheet = sheet,
                    bpm = bpm,
                    instrument = inst,
                    anchorMidi = anchor,
                    sourceLabel = "editor",
                )
            }
            created.onSuccess {
                val all = withContext(ioDispatcher) { templateStore.loadAll() }
                _uiState.update { it.copy(savedTemplates = all, editorError = null) }
                postNotice(R.string.music_wb_tpl_saved_toast)
            }.onFailure { err ->
                val code = (err as? BuguSheetException)?.code ?: BuguSheetErrorCode.INVALID
                _uiState.update { it.copy(editorError = code) }
            }
        }
    }

    fun loadSavedTemplate(template: SavedMusicTemplate) {
        synthPlayer.stop()
        val notes = template.notes.ifEmpty {
            runCatching { BuguSheetParser.parse(template.sheet, template.bpm.toDouble()).notes }
                .getOrDefault(emptyList())
        }
        val seq = TileSequenceMapper.buildTileSequence(notes, anchorMidi = template.anchorMidi) ?: return
        val inst = MusicInstrument.fromId(template.instrument)
        val piece = ActiveMusicPiece(
            title = template.name,
            bpm = template.bpm,
            notes = notes,
            sheetText = template.sheet.ifBlank { TileSequenceMapper.toSevenScaleSheet(seq, template.bpm) },
            anchorMidi = template.anchorMidi,
            tileSequence = seq,
            sourceTag = "template",
        )
        applyActivePiece(piece = piece, preferredInstrument = inst, switchToPlayTab = true)
        _uiState.update {
            it.copy(
                editorName = template.name,
                editorBpmText = template.bpm.toString(),
                editorSheetText = piece.sheetText,
                editorInstrument = inst,
                editorError = null,
                selectedAnchorMidi = template.anchorMidi,
            )
        }
    }

    fun deleteSavedTemplate(id: String) {
        viewModelScope.launch {
            val res = withContext(ioDispatcher) { templateStore.deleteTemplate(id) }
            res.onSuccess { next ->
                _uiState.update { it.copy(savedTemplates = next) }
                postNotice(R.string.music_wb_tpl_deleted_toast)
            }
        }
    }

    // ---- Tab 4: 演奏与试听 ----

    fun selectPlayInstrument(instrument: MusicInstrument) {
        synthPlayer.stop()
        val current = _uiState.value
        val plan = current.activePiece?.let { piece ->
            MusicTimelineBuilder.buildFromTileSequence(
                sequence = piece.tileSequence,
                bpm = piece.bpm,
                instrument = instrument,
                leadInMs = current.leadInMs,
            )
        }
        _uiState.update {
            it.copy(
                playInstrument = instrument,
                synthTimbre = SynthTimbre.fromInstrument(instrument),
                playbackPlan = plan,
            )
        }
    }

    fun selectSynthTimbre(timbre: SynthTimbre) {
        synthPlayer.stop()
        _uiState.update { it.copy(synthTimbre = timbre) }
    }

    fun updateLeadInMs(leadInMs: Int) {
        val clamped = leadInMs.coerceIn(0, MusicTimelineBuilder.MAX_LEAD_IN_MS)
        val current = _uiState.value
        val plan = current.activePiece?.let { piece ->
            MusicTimelineBuilder.buildFromTileSequence(
                sequence = piece.tileSequence,
                bpm = piece.bpm,
                instrument = current.playInstrument,
                leadInMs = clamped,
            )
        }
        _uiState.update { it.copy(leadInMs = clamped, playbackPlan = plan) }
    }

    fun togglePreview() {
        val state = _uiState.value
        val plan = state.playbackPlan ?: return
        if (!plan.isPlayable) return
        when {
            state.synthState.isPlaying -> synthPlayer.pause()
            state.synthState.isPaused -> synthPlayer.resume()
            else -> synthPlayer.play(payload = plan.payload, timbre = state.synthTimbre)
        }
    }

    fun stopPreview() {
        synthPlayer.stop()
    }

    fun seekPreview(positionMs: Int) {
        synthPlayer.seekTo(positionMs)
    }

    fun exportPlanJson(): String? {
        val plan = _uiState.value.playbackPlan ?: return null
        if (!plan.isPlayable) return null
        return plan.toPlanJson()
    }

    override fun onCleared() {
        synthPlayer.release()
        super.onCleared()
    }

    private fun applyActivePiece(
        piece: ActiveMusicPiece,
        preferredInstrument: MusicInstrument,
        switchToPlayTab: Boolean,
    ) {
        pieceMutationSeq.incrementAndGet()
        val leadIn = _uiState.value.leadInMs
        val plan = MusicTimelineBuilder.buildFromTileSequence(
            sequence = piece.tileSequence,
            bpm = piece.bpm,
            instrument = preferredInstrument,
            leadInMs = leadIn,
        )
        _uiState.update { prev ->
            prev.copy(
                activePiece = piece,
                playInstrument = preferredInstrument,
                synthTimbre = SynthTimbre.fromInstrument(preferredInstrument),
                playbackPlan = plan,
                activeTab = if (switchToPlayTab) MusicWorkbenchTab.PLAY_AUDITION else prev.activeTab,
            )
        }
    }

    private fun postNotice(@StringRes messageRes: Int) {
        val token = ++noticeSeq
        _uiState.update { it.copy(notice = MusicUiNotice(token = token, messageRes = messageRes)) }
    }

    companion object {
        fun applySongFilters(
            songs: List<BuguSong>,
            query: String,
            instrument: String?,
            difficulty: Int?,
        ): List<BuguSong> {
            val needle = query.trim().lowercase(Locale.ROOT)
            return songs.filter { song ->
                if (instrument != null && !song.instrument.equals(instrument, ignoreCase = true)) {
                    return@filter false
                }
                if (difficulty != null && song.difficulty != difficulty) {
                    return@filter false
                }
                if (needle.isEmpty()) return@filter true
                song.title.lowercase(Locale.ROOT).contains(needle) ||
                    song.subtitle?.lowercase(Locale.ROOT)?.contains(needle) == true ||
                    song.author?.lowercase(Locale.ROOT)?.contains(needle) == true ||
                    song.tags.any { it.lowercase(Locale.ROOT).contains(needle) }
            }
        }

        private fun mapMidiErrorRes(code: MidiImportErrorCode): Int = when (code) {
            MidiImportErrorCode.INVALID -> R.string.music_wb_tr_err_midi_invalid
            MidiImportErrorCode.UNSUPPORTED -> R.string.music_wb_tr_err_midi_unsupported
            MidiImportErrorCode.NO_NOTES -> R.string.music_wb_tr_err_midi_empty
            MidiImportErrorCode.FILE_TOO_LARGE -> R.string.music_wb_tr_err_read
        }

        private fun mapWavErrorRes(code: WavTranscribeErrorCode): Int = when (code) {
            WavTranscribeErrorCode.INVALID_WAV -> R.string.music_wb_tr_err_wav_invalid
            WavTranscribeErrorCode.UNSUPPORTED_FORMAT -> R.string.music_wb_tr_err_wav_format
            WavTranscribeErrorCode.FILE_TOO_LARGE -> R.string.music_wb_tr_err_read
            WavTranscribeErrorCode.NO_MELODY -> R.string.music_wb_tr_err_wav_nomelody
        }

        @Suppress("UNCHECKED_CAST")
        fun defaultFactory(
            context: Context,
            httpClientHelper: HttpClientHelper? = null,
        ): ViewModelProvider.Factory = object : ViewModelProvider.Factory {
            override fun <T : ViewModel> create(modelClass: Class<T>): T {
                val appContext = context.applicationContext
                val resolvedHttp = httpClientHelper
                    ?: GlobalContext.getOrNull()?.getOrNull<HttpClientHelper>()
                    ?: HttpClientHelper(
                        OkHttpClient.Builder()
                            .connectTimeout(20, TimeUnit.SECONDS)
                            .readTimeout(30, TimeUnit.SECONDS)
                            .writeTimeout(30, TimeUnit.SECONDS)
                            .build(),
                    )
                val libraryClient = BuguLibraryClient(
                    httpClientHelper = resolvedHttp,
                    cacheDir = File(appContext.cacheDir, "music"),
                )
                val templateStore = MusicTemplateStore(appContext)
                val synthPlayer = MusicSynthPlayer()
                return MusicWorkbenchViewModel(
                    libraryClient = libraryClient,
                    templateStore = templateStore,
                    synthPlayer = synthPlayer,
                ) as T
            }
        }
    }
}
