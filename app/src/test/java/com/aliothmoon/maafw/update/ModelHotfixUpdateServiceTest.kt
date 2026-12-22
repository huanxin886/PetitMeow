package com.aliothmoon.maafw.update

import com.aliothmoon.maafw.BuildConfig
import com.aliothmoon.maafw.MaaDispatchers
import com.aliothmoon.maafw.project.ModelHotfixConstants
import com.aliothmoon.maafw.project.ModelHotfixGroup
import com.aliothmoon.maafw.project.ModelHotfixInstallPolicy
import com.aliothmoon.maafw.project.ModelHotfixManager
import com.aliothmoon.maafw.project.ModelHotfixRejectionCode
import com.aliothmoon.maafw.project.ModelPackManifest
import com.aliothmoon.maafw.project.ModelPackManifestEntry
import com.aliothmoon.maafw.util.HttpClientHelper
import io.github.huanxin886.petitmeow.core.crypto.sha256Hex
import io.github.huanxin886.petitmeow.core.json.AppJson
import io.mockk.every
import io.mockk.mockkObject
import io.mockk.unmockkObject
import kotlinx.coroutines.CancellationException
import kotlinx.coroutines.Dispatchers
import kotlinx.coroutines.Job
import kotlinx.coroutines.launch
import kotlinx.coroutines.test.runTest
import kotlinx.coroutines.withContext
import okhttp3.Interceptor
import okhttp3.MediaType.Companion.toMediaType
import okhttp3.OkHttpClient
import okhttp3.Protocol
import okhttp3.Response
import okhttp3.ResponseBody.Companion.toResponseBody
import org.junit.After
import org.junit.Assert.assertEquals
import org.junit.Assert.assertFalse
import org.junit.Assert.assertTrue
import org.junit.Before
import org.junit.Rule
import org.junit.Test
import org.junit.rules.TemporaryFolder
import java.io.ByteArrayOutputStream
import java.io.File
import java.util.concurrent.atomic.AtomicBoolean
import java.util.concurrent.atomic.AtomicInteger
import java.util.zip.ZipEntry
import java.util.zip.ZipOutputStream

class ModelHotfixUpdateServiceTest {

    @get:Rule
    val temp = TemporaryFolder()

    @Before
    fun setUp() {
        mockkObject(MaaDispatchers)
        every { MaaDispatchers.Default } returns Dispatchers.Unconfined
        every { MaaDispatchers.IO } returns Dispatchers.Unconfined
    }

    @After
    fun tearDown() {
        unmockkObject(MaaDispatchers)
    }

    private fun validOnnxBytes(tag: String): ByteArray {
        val payload = tag.toByteArray(Charsets.UTF_8)
        return byteArrayOf(0x08, 0x08, 0x12, payload.size.toByte()) + payload
    }

    private fun makeZip(entries: Map<String, ByteArray>): ByteArray {
        val bos = ByteArrayOutputStream()
        ZipOutputStream(bos).use { zos ->
            entries.forEach { (name, bytes) ->
                zos.putNextEntry(ZipEntry(name))
                zos.write(bytes)
                zos.closeEntry()
            }
        }
        return bos.toByteArray()
    }

    private fun createService(helper: HttpClientHelper): ModelHotfixUpdateService = ModelHotfixUpdateService(
        helper = helper,
        githubApi = GitHubReleasesApi(helper),
        mirrorApi = MirrorChyanLatestApi(helper),
        downloader = OkHttpUpdateDownloader(helper),
    )

    @Test
    fun `checkModelUpdates parses remote manifest diffs local hotfix and bundled models and groups into 4 categories`() =
        runTest {
            val baseDir = temp.newFolder("check_base")
            val piRoot = File(baseDir, "pi").apply { mkdirs() }

            val bundledFish = validOnnxBytes("fish-bundled-v1")
            val hotfixReticle = validOnnxBytes("reticle-hotfix-v2")
            val remoteChopV2 = validOnnxBytes("chop-remote-v2")
            val remoteOcrFuture = validOnnxBytes("ocr-future-abi")

            File(piRoot, "resource/model/detect/fishing/fish_det_int8.onnx").apply {
                parentFile!!.mkdirs()
                writeBytes(bundledFish)
            }
            File(piRoot, "resource/model/tree/chop_tile_seg_int8.onnx").apply {
                parentFile!!.mkdirs()
                writeBytes(validOnnxBytes("chop-bundled-old"))
            }
            val reticleTmp = File(baseDir, "reticle.onnx").apply { writeBytes(hotfixReticle) }
            ModelHotfixManager.installSingleModelFile(
                sourceFile = reticleTmp,
                relativePath = "model/coastal/reticle_cls_int8.onnx",
                baseDir = baseDir,
            )

            val manifest = ModelPackManifest(
                schemaVersion = 1,
                version = "0.3.12",
                minAgentAbiRev = BuildConfig.PETIT_AGENT_ABI_LAYOUT_REV,
                scope = "all",
                models = listOf(
                    ModelPackManifestEntry(
                        id = "fish_det_int8",
                        role = "fish_shadow_detector_int8",
                        group = "fishing",
                        path = "model/detect/fishing/fish_det_int8.onnx",
                        precision = "int8",
                        version = "0.3.12",
                        size = bundledFish.size.toLong(),
                        sha256 = sha256Hex(bundledFish),
                        minAgentAbiRev = BuildConfig.PETIT_AGENT_ABI_LAYOUT_REV,
                    ),
                    ModelPackManifestEntry(
                        id = "reticle_cls_int8",
                        role = "reticle_classifier_int8",
                        group = "fishing",
                        path = "model/coastal/reticle_cls_int8.onnx",
                        precision = "int8",
                        version = "0.3.12",
                        size = hotfixReticle.size.toLong(),
                        sha256 = sha256Hex(hotfixReticle),
                        minAgentAbiRev = BuildConfig.PETIT_AGENT_ABI_LAYOUT_REV,
                    ),
                    ModelPackManifestEntry(
                        id = "chop_tile_seg_int8",
                        role = "chop_tile_segmenter_int8",
                        group = "woodcutting",
                        path = "model/tree/chop_tile_seg_int8.onnx",
                        precision = "int8",
                        version = "0.3.12",
                        size = remoteChopV2.size.toLong(),
                        sha256 = sha256Hex(remoteChopV2),
                        minAgentAbiRev = BuildConfig.PETIT_AGENT_ABI_LAYOUT_REV,
                        assetName = "petitmeow-model-chop_tile_seg_int8-v0.3.12.onnx",
                    ),
                    ModelPackManifestEntry(
                        id = "ocr_det",
                        role = "ocr_det",
                        group = "ocr",
                        path = "model/ocr/det.onnx",
                        precision = "fp16",
                        version = "0.3.12",
                        size = remoteOcrFuture.size.toLong(),
                        sha256 = sha256Hex(remoteOcrFuture),
                        minAgentAbiRev = 9999_99_99_99L,
                    ),
                ),
            )
            val manifestJson = AppJson.DefaultEncoded.encodeToString(ModelPackManifest.serializer(), manifest)
            val packSha = "d".repeat(64)
            val releasesJson = """
                [
                  {
                    "tag_name": "v0.3.12",
                    "prerelease": false,
                    "assets": [
                      {
                        "name": "petitmeow-models-manifest-v0.3.12.json",
                        "state": "uploaded",
                        "browser_download_url": "https://github.com/huanxin886/PetitMeow/releases/download/v0.3.12/petitmeow-models-manifest-v0.3.12.json"
                      },
                      {
                        "name": "petitmeow-model-chop_tile_seg_int8-v0.3.12.onnx",
                        "state": "uploaded",
                        "browser_download_url": "https://github.com/huanxin886/PetitMeow/releases/download/v0.3.12/petitmeow-model-chop_tile_seg_int8-v0.3.12.onnx"
                      },
                      {
                        "name": "petitmeow-model-pack-woodcutting-v0.3.12.zip",
                        "state": "uploaded",
                        "browser_download_url": "https://github.com/huanxin886/PetitMeow/releases/download/v0.3.12/petitmeow-model-pack-woodcutting-v0.3.12.zip",
                        "digest": "sha256:$packSha"
                      }
                    ]
                  }
                ]
            """.trimIndent()

            val recording = RecordingHttpClientHelper(
                FakeHttpResponse(200, releasesJson),
                FakeHttpResponse(200, manifestJson),
            )
            val service = createService(recording.mock)

            val res = service.checkModelUpdates(
                githubRepository = "huanxin886/PetitMeow",
                channel = UpdateChannel.STABLE,
                baseDir = baseDir,
                currentAgentAbiRev = BuildConfig.PETIT_AGENT_ABI_LAYOUT_REV,
            ) as ModelUpdateCheckResult.Ready

            val byId = res.report.items.associateBy { it.id }
            assertEquals(ModelUpdateStatus.UP_TO_DATE, byId.getValue("fish_det_int8").status)
            assertEquals(ModelLocalSource.BUNDLED, byId.getValue("fish_det_int8").localSource)

            assertEquals(ModelUpdateStatus.UP_TO_DATE, byId.getValue("reticle_cls_int8").status)
            assertEquals(ModelLocalSource.MODEL_HOTFIX, byId.getValue("reticle_cls_int8").localSource)

            val chop = byId.getValue("chop_tile_seg_int8")
            assertEquals(ModelUpdateStatus.UPDATE_AVAILABLE, chop.status)
            assertTrue(chop.isDownloadable)
            assertEquals(packSha, chop.groupPackSha256)

            assertEquals(ModelUpdateStatus.INCOMPATIBLE_ABI, byId.getValue("ocr_det").status)
            assertFalse(byId.getValue("ocr_det").isDownloadable)

            assertEquals(2, res.report.itemsByGroup[ModelHotfixGroup.FISHING]?.size)
            assertEquals(1, res.report.itemsByGroup[ModelHotfixGroup.WOODCUTTING]?.size)
            assertEquals(0, res.report.itemsByGroup[ModelHotfixGroup.EXPLORE]?.size)
            assertEquals(1, res.report.itemsByGroup[ModelHotfixGroup.OCR]?.size)
        }

    @Test
    fun `updateSingleModel and updateModelsBatch reuse group zip emit progress and isolate single failure`() =
        runTest {
            val baseDir = temp.newFolder("batch_e2e")
            val cacheDir = temp.newFolder("batch_cache")

            val tileBytes = validOnnxBytes("woodcut-tile-v2")
            val viewgenBytes = validOnnxBytes("woodcut-viewgen-v2")
            val directGoodBytes = validOnnxBytes("fish-direct-v2")
            val directBadBytes = byteArrayOf(0xFF.toByte(), 0xEE.toByte(), 0x01, 0x02) // 非法 ONNX 头

            val packManifest = ModelPackManifest(
                schemaVersion = 1,
                version = "0.3.12",
                minAgentAbiRev = BuildConfig.PETIT_AGENT_ABI_LAYOUT_REV,
                scope = "woodcutting",
                models = listOf(
                    ModelPackManifestEntry(
                        id = "chop_tile_seg_int8",
                        role = "chop_tile_segmenter_int8",
                        group = "woodcutting",
                        path = "model/tree/chop_tile_seg_int8.onnx",
                        precision = "int8",
                        version = "0.3.12",
                        size = tileBytes.size.toLong(),
                        sha256 = sha256Hex(tileBytes),
                        minAgentAbiRev = BuildConfig.PETIT_AGENT_ABI_LAYOUT_REV,
                    ),
                    ModelPackManifestEntry(
                        id = "chop_viewgen_seg_int8",
                        role = "chop_viewgen_segmenter_int8",
                        group = "woodcutting",
                        path = "model/tree/chop_viewgen_seg_int8.onnx",
                        precision = "int8",
                        version = "0.3.12",
                        size = viewgenBytes.size.toLong(),
                        sha256 = sha256Hex(viewgenBytes),
                        minAgentAbiRev = BuildConfig.PETIT_AGENT_ABI_LAYOUT_REV,
                    ),
                ),
            )
            val groupZipBytes = makeZip(
                mapOf(
                    ModelHotfixConstants.MODEL_PACK_MANIFEST_FILE_NAME to AppJson.DefaultEncoded
                        .encodeToString(ModelPackManifest.serializer(), packManifest)
                        .toByteArray(Charsets.UTF_8),
                    "model/tree/chop_tile_seg_int8.onnx" to tileBytes,
                    "model/tree/chop_viewgen_seg_int8.onnx" to viewgenBytes,
                ),
            )
            val groupZipSha = sha256Hex(groupZipBytes)
            val groupUrl = "https://github.com/huanxin886/PetitMeow/releases/download/v0.3.12/petitmeow-model-pack-woodcutting-v0.3.12.zip"
            val directGoodUrl = "https://github.com/huanxin886/PetitMeow/releases/download/v0.3.12/petitmeow-model-fish_det_int8-v0.3.12.onnx"
            val directBadUrl = "https://github.com/huanxin886/PetitMeow/releases/download/v0.3.12/petitmeow-model-reticle_cls_int8-v0.3.12.onnx"

            val groupDownloadCount = AtomicInteger(0)
            val okHttp = OkHttpClient.Builder()
                .addInterceptor(
                    Interceptor { chain ->
                        val req = chain.request()
                        val bodyBytes = when (req.url.toString()) {
                            groupUrl -> {
                                groupDownloadCount.incrementAndGet()
                                groupZipBytes
                            }

                            directGoodUrl -> directGoodBytes
                            directBadUrl -> directBadBytes
                            else -> error("Unexpected URL: ${req.url}")
                        }
                        Response.Builder()
                            .request(req)
                            .protocol(Protocol.HTTP_1_1)
                            .code(200)
                            .message("OK")
                            .body(bodyBytes.toResponseBody("application/octet-stream".toMediaType()))
                            .build()
                    },
                )
                .build()
            val service = createService(HttpClientHelper(okHttp))

            // 1. 单模型直链更新
            val directGoodItem = RemoteModelUpdateItem(
                id = "fish_det_int8",
                role = "fish_shadow_detector_int8",
                group = ModelHotfixGroup.FISHING,
                relativePath = "model/detect/fishing/fish_det_int8.onnx",
                precision = "int8",
                version = "0.3.12",
                sizeBytes = directGoodBytes.size.toLong(),
                remoteSha256 = sha256Hex(directGoodBytes),
                localSha256 = null,
                localSource = ModelLocalSource.MISSING,
                minAgentAbiRev = BuildConfig.PETIT_AGENT_ABI_LAYOUT_REV,
                status = ModelUpdateStatus.UPDATE_AVAILABLE,
                directDownloadUrl = directGoodUrl,
            )
            val idleCalled = AtomicBoolean(false)
            val refreshCalled = AtomicBoolean(false)
            val singleRes = service.updateSingleModel(
                item = directGoodItem,
                baseDir = baseDir,
                policy = ModelHotfixInstallPolicy(currentAgentAbiRev = BuildConfig.PETIT_AGENT_ABI_LAYOUT_REV),
                downloadCacheDir = cacheDir,
                runUnderIdleGate = { block ->
                    idleCalled.set(true)
                    block()
                },
                onInstalledRefresh = { refreshCalled.set(true) },
            ) as SingleModelUpdateOutcome.Installed

            assertTrue(idleCalled.get())
            assertTrue(refreshCalled.get())
            assertEquals("fish_det_int8", singleRes.entry.id)
            assertTrue(File(baseDir, "pi/model-hotfix/model/detect/fishing/fish_det_int8.onnx").isFile)

            // 2. 分批更新：2 个同组模型（复用 1 次组 zip 下载）+ 1 个损坏直链模型（部分失败隔离）
            val batchItems = listOf(
                RemoteModelUpdateItem(
                    id = "chop_tile_seg_int8",
                    role = "chop_tile_segmenter_int8",
                    group = ModelHotfixGroup.WOODCUTTING,
                    relativePath = "model/tree/chop_tile_seg_int8.onnx",
                    precision = "int8",
                    version = "0.3.12",
                    sizeBytes = tileBytes.size.toLong(),
                    remoteSha256 = sha256Hex(tileBytes),
                    localSha256 = null,
                    localSource = ModelLocalSource.MISSING,
                    minAgentAbiRev = BuildConfig.PETIT_AGENT_ABI_LAYOUT_REV,
                    status = ModelUpdateStatus.UPDATE_AVAILABLE,
                    groupPackDownloadUrl = groupUrl,
                    groupPackSha256 = groupZipSha,
                ),
                RemoteModelUpdateItem(
                    id = "chop_viewgen_seg_int8",
                    role = "chop_viewgen_segmenter_int8",
                    group = ModelHotfixGroup.WOODCUTTING,
                    relativePath = "model/tree/chop_viewgen_seg_int8.onnx",
                    precision = "int8",
                    version = "0.3.12",
                    sizeBytes = viewgenBytes.size.toLong(),
                    remoteSha256 = sha256Hex(viewgenBytes),
                    localSha256 = null,
                    localSource = ModelLocalSource.MISSING,
                    minAgentAbiRev = BuildConfig.PETIT_AGENT_ABI_LAYOUT_REV,
                    status = ModelUpdateStatus.UPDATE_AVAILABLE,
                    groupPackDownloadUrl = groupUrl,
                    groupPackSha256 = groupZipSha,
                ),
                RemoteModelUpdateItem(
                    id = "reticle_cls_int8",
                    role = "reticle_classifier_int8",
                    group = ModelHotfixGroup.FISHING,
                    relativePath = "model/coastal/reticle_cls_int8.onnx",
                    precision = "int8",
                    version = "0.3.12",
                    sizeBytes = directBadBytes.size.toLong(),
                    remoteSha256 = sha256Hex(directBadBytes),
                    localSha256 = null,
                    localSource = ModelLocalSource.MISSING,
                    minAgentAbiRev = BuildConfig.PETIT_AGENT_ABI_LAYOUT_REV,
                    status = ModelUpdateStatus.UPDATE_AVAILABLE,
                    directDownloadUrl = directBadUrl,
                ),
            )
            val progressLog = mutableListOf<ModelBatchProgress>()
            val batchRefreshCount = AtomicInteger(0)

            val batchReport = service.updateModelsBatch(
                items = batchItems,
                baseDir = baseDir,
                policy = ModelHotfixInstallPolicy(currentAgentAbiRev = BuildConfig.PETIT_AGENT_ABI_LAYOUT_REV),
                downloadCacheDir = cacheDir,
                onItemProgress = { progressLog += it },
                onInstalledRefresh = { batchRefreshCount.incrementAndGet() },
            )

            assertEquals("Shared woodcutting pack must be downloaded only once", 1, groupDownloadCount.get())
            assertEquals(1, batchRefreshCount.get())
            assertEquals(setOf("chop_tile_seg_int8", "chop_viewgen_seg_int8"), batchReport.succeeded.map { it.id }.toSet())
            assertEquals(1, batchReport.failed.size)
            assertEquals("reticle_cls_int8", batchReport.failed.single().modelId)
            assertEquals(ModelHotfixRejectionCode.INVALID_ONNX_HEADER, batchReport.failed.single().code)

            assertEquals(
                listOf(
                    ModelBatchProgress(0, 3, "chop_tile_seg_int8", ModelBatchPhase.DOWNLOADING),
                    ModelBatchProgress(0, 3, "chop_tile_seg_int8", ModelBatchPhase.INSTALLING),
                    ModelBatchProgress(1, 3, "chop_tile_seg_int8", ModelBatchPhase.DONE),
                    ModelBatchProgress(2, 3, "chop_viewgen_seg_int8", ModelBatchPhase.DONE),
                    ModelBatchProgress(2, 3, "reticle_cls_int8", ModelBatchPhase.DOWNLOADING),
                    ModelBatchProgress(3, 3, "reticle_cls_int8", ModelBatchPhase.FAILED),
                ),
                progressLog,
            )
            assertTrue(File(baseDir, "pi/model-hotfix/model/tree/chop_tile_seg_int8.onnx").isFile)
            assertTrue(File(baseDir, "pi/model-hotfix/model/tree/chop_viewgen_seg_int8.onnx").isFile)
            assertFalse(File(baseDir, "pi/model-hotfix/model/coastal/reticle_cls_int8.onnx").exists())
            assertTrue("Temporary downloaded files must be cleaned up", cacheDir.listFiles().orEmpty().isEmpty())
        }

    @Test
    fun `updateModelsBatch triggers onInstalledRefresh when cancelled mid-batch and excludes incompatible abi from packUrlCounts`() =
        runTest {
            val baseDir = temp.newFolder("batch_cancel_abi")
            val cacheDir = temp.newFolder("batch_cancel_cache")

            val tileBytes = validOnnxBytes("tile-direct-only")
            val fishBytes = validOnnxBytes("fish-before-cancel")
            val tileDirectUrl = "https://github.com/huanxin886/PetitMeow/releases/download/v0.3.12/petitmeow-model-chop_tile_seg_int8-v0.3.12.onnx"
            val fishDirectUrl = "https://github.com/huanxin886/PetitMeow/releases/download/v0.3.12/petitmeow-model-fish_det_int8-v0.3.12.onnx"
            val sharedGroupZipUrl = "https://github.com/huanxin886/PetitMeow/releases/download/v0.3.12/petitmeow-model-pack-woodcutting-v0.3.12.zip"
            val cancelUrl = "https://github.com/huanxin886/PetitMeow/releases/download/v0.3.12/petitmeow-model-reticle_cls_int8-v0.3.12.onnx"

            // 1. 验证 INCOMPATIBLE_ABI 不污染 packUrlCounts：同组 1 个兼容（有直链）+ 1 个不兼容共享同组 zip -> 走直链不下载整组 zip
            val groupDownloads = AtomicInteger(0)
            val directDownloads = AtomicInteger(0)
            val okHttpAbi = OkHttpClient.Builder()
                .addInterceptor { chain ->
                    val req = chain.request()
                    val bodyBytes = when (req.url.toString()) {
                        tileDirectUrl -> {
                            directDownloads.incrementAndGet()
                            tileBytes
                        }
                        sharedGroupZipUrl -> {
                            groupDownloads.incrementAndGet()
                            error("Group zip must not be downloaded when only 1 compatible item exists")
                        }
                        else -> error("Unexpected URL: ${req.url}")
                    }
                    Response.Builder()
                        .request(req)
                        .protocol(Protocol.HTTP_1_1)
                        .code(200)
                        .message("OK")
                        .body(bodyBytes.toResponseBody("application/octet-stream".toMediaType()))
                        .build()
                }
                .build()
            val abiService = createService(HttpClientHelper(okHttpAbi))
            val abiProgress = mutableListOf<ModelBatchProgress>()
            val abiReport = abiService.updateModelsBatch(
                items = listOf(
                    RemoteModelUpdateItem(
                        id = "chop_tile_seg_int8",
                        role = "chop_tile_segmenter_int8",
                        group = ModelHotfixGroup.WOODCUTTING,
                        relativePath = "model/tree/chop_tile_seg_int8.onnx",
                        precision = "int8",
                        version = "0.3.12",
                        sizeBytes = tileBytes.size.toLong(),
                        remoteSha256 = sha256Hex(tileBytes),
                        localSha256 = null,
                        localSource = ModelLocalSource.MISSING,
                        minAgentAbiRev = BuildConfig.PETIT_AGENT_ABI_LAYOUT_REV,
                        status = ModelUpdateStatus.UPDATE_AVAILABLE,
                        directDownloadUrl = tileDirectUrl,
                        groupPackDownloadUrl = sharedGroupZipUrl,
                        groupPackSha256 = "e".repeat(64),
                    ),
                    RemoteModelUpdateItem(
                        id = "chop_viewgen_seg_int8",
                        role = "chop_viewgen_segmenter_int8",
                        group = ModelHotfixGroup.WOODCUTTING,
                        relativePath = "model/tree/chop_viewgen_seg_int8.onnx",
                        precision = "int8",
                        version = "0.3.12",
                        sizeBytes = 64L,
                        remoteSha256 = "f".repeat(64),
                        localSha256 = null,
                        localSource = ModelLocalSource.MISSING,
                        minAgentAbiRev = 9999_99_99_99L,
                        status = ModelUpdateStatus.INCOMPATIBLE_ABI,
                        directDownloadUrl = null,
                        groupPackDownloadUrl = sharedGroupZipUrl,
                        groupPackSha256 = "e".repeat(64),
                    ),
                ),
                baseDir = baseDir,
                policy = ModelHotfixInstallPolicy(currentAgentAbiRev = BuildConfig.PETIT_AGENT_ABI_LAYOUT_REV),
                downloadCacheDir = cacheDir,
                onItemProgress = { abiProgress += it },
            )
            assertEquals(0, groupDownloads.get())
            assertEquals(1, directDownloads.get())
            assertEquals(listOf("chop_tile_seg_int8"), abiReport.succeeded.map { it.id })
            assertEquals(ModelHotfixRejectionCode.AGENT_ABI_TOO_OLD, abiReport.failed.single().code)
            assertEquals(
                listOf(
                    ModelBatchProgress(1, 2, "chop_viewgen_seg_int8", ModelBatchPhase.FAILED),
                    ModelBatchProgress(1, 2, "chop_tile_seg_int8", ModelBatchPhase.DOWNLOADING),
                    ModelBatchProgress(2, 2, "chop_tile_seg_int8", ModelBatchPhase.DONE),
                ),
                abiProgress,
            )

            // 2. 分批中途取消：首条模型已落盘，第二条开始下载时取消真实协程 -> 必须在 finally(NonCancellable) 触发可挂起的 onInstalledRefresh()
            val cancelRefreshCount = AtomicInteger(0)
            val okHttpCancel = OkHttpClient.Builder()
                .addInterceptor { chain ->
                    val req = chain.request()
                    when (req.url.toString()) {
                        fishDirectUrl -> Response.Builder()
                            .request(req)
                            .protocol(Protocol.HTTP_1_1)
                            .code(200)
                            .message("OK")
                            .body(fishBytes.toResponseBody("application/octet-stream".toMediaType()))
                            .build()

                        cancelUrl -> Response.Builder()
                            .request(req)
                            .protocol(Protocol.HTTP_1_1)
                            .code(200)
                            .message("OK")
                            .body(fishBytes.toResponseBody("application/octet-stream".toMediaType()))
                            .build()

                        else -> error("Unexpected URL: ${req.url}")
                    }
                }
                .build()
            val cancelService = createService(HttpClientHelper(okHttpCancel))
            val cancelProgress = mutableListOf<ModelBatchProgress>()
            var caughtCancel = false
            var batchJob: Job? = null
            batchJob = launch {
                try {
                    cancelService.updateModelsBatch(
                        items = listOf(
                            RemoteModelUpdateItem(
                                id = "fish_det_int8",
                                role = "fish_shadow_detector_int8",
                                group = ModelHotfixGroup.FISHING,
                                relativePath = "model/detect/fishing/fish_det_int8.onnx",
                                precision = "int8",
                                version = "0.3.12",
                                sizeBytes = fishBytes.size.toLong(),
                                remoteSha256 = sha256Hex(fishBytes),
                                localSha256 = null,
                                localSource = ModelLocalSource.MISSING,
                                minAgentAbiRev = BuildConfig.PETIT_AGENT_ABI_LAYOUT_REV,
                                status = ModelUpdateStatus.UPDATE_AVAILABLE,
                                directDownloadUrl = fishDirectUrl,
                            ),
                            RemoteModelUpdateItem(
                                id = "reticle_cls_int8",
                                role = "reticle_classifier_int8",
                                group = ModelHotfixGroup.FISHING,
                                relativePath = "model/coastal/reticle_cls_int8.onnx",
                                precision = "int8",
                                version = "0.3.12",
                                sizeBytes = fishBytes.size.toLong(),
                                remoteSha256 = sha256Hex(fishBytes),
                                localSha256 = null,
                                localSource = ModelLocalSource.MISSING,
                                minAgentAbiRev = BuildConfig.PETIT_AGENT_ABI_LAYOUT_REV,
                                status = ModelUpdateStatus.UPDATE_AVAILABLE,
                                directDownloadUrl = cancelUrl,
                            ),
                        ),
                        baseDir = baseDir,
                        policy = ModelHotfixInstallPolicy(currentAgentAbiRev = BuildConfig.PETIT_AGENT_ABI_LAYOUT_REV),
                        downloadCacheDir = cacheDir,
                        onItemProgress = { prog ->
                            cancelProgress += prog
                            if (prog.modelId == "reticle_cls_int8" && prog.phase == ModelBatchPhase.DOWNLOADING) {
                                batchJob?.cancel(CancellationException("user cancelled second model"))
                            }
                        },
                        onInstalledRefresh = {
                            // 使用真实挂起点验证 NonCancellable 确实阻止了已取消协程跳过刷新
                            withContext(Dispatchers.Default) {
                                cancelRefreshCount.incrementAndGet()
                            }
                        },
                    )
                } catch (_: CancellationException) {
                    caughtCancel = true
                }
            }
            batchJob.join()

            assertTrue("CancellationException must propagate", caughtCancel)
            assertEquals("Already installed model must trigger refresh on mid-batch cancellation", 1, cancelRefreshCount.get())
            assertTrue(File(baseDir, "pi/model-hotfix/model/detect/fishing/fish_det_int8.onnx").isFile)
            assertEquals(
                listOf(
                    ModelBatchProgress(0, 2, "fish_det_int8", ModelBatchPhase.DOWNLOADING),
                    ModelBatchProgress(1, 2, "fish_det_int8", ModelBatchPhase.DONE),
                    ModelBatchProgress(1, 2, "reticle_cls_int8", ModelBatchPhase.DOWNLOADING),
                ),
                cancelProgress,
            )
            assertTrue(cacheDir.listFiles().orEmpty().isEmpty())
        }

    @Test
    fun `mirrorchyan model check resolve and install succeeds end-to-end with cdk and reports up-to-date`() =
        runTest {
            val baseDir = temp.newFolder("mirror_model_e2e")
            val cacheDir = temp.newFolder("mirror_model_cache")

            val fishBytes = validOnnxBytes("mirror-fish-v12")
            val packManifest = ModelPackManifest(
                schemaVersion = 1,
                version = "0.3.12",
                minAgentAbiRev = BuildConfig.PETIT_AGENT_ABI_LAYOUT_REV,
                scope = "all",
                models = listOf(
                    ModelPackManifestEntry(
                        id = "fish_det_int8",
                        role = "fish_shadow_detector_int8",
                        group = "fishing",
                        path = "model/detect/fishing/fish_det_int8.onnx",
                        precision = "int8",
                        version = "0.3.12",
                        size = fishBytes.size.toLong(),
                        sha256 = sha256Hex(fishBytes),
                        minAgentAbiRev = BuildConfig.PETIT_AGENT_ABI_LAYOUT_REV,
                    ),
                ),
            )
            val bundleZip = makeZip(
                mapOf(
                    ModelHotfixConstants.MODEL_PACK_MANIFEST_FILE_NAME to AppJson.DefaultEncoded
                        .encodeToString(ModelPackManifest.serializer(), packManifest)
                        .toByteArray(Charsets.UTF_8),
                    "model/detect/fishing/fish_det_int8.onnx" to fishBytes,
                ),
            )
            val bundleSha = sha256Hex(bundleZip)
            val downloadUrl = "https://mirror.example.com/tokens/model-bundle-0312"

            val anonJson = """
                {
                  "code": 0,
                  "msg": "success",
                  "data": {
                    "version_name": "0.3.12",
                    "sha256": "$bundleSha",
                    "release_note": "MirrorChyan model pack"
                  }
                }
            """.trimIndent()
            val resolvedJson = """
                {
                  "code": 0,
                  "msg": "success",
                  "data": {
                    "version_name": "0.3.12",
                    "url": "$downloadUrl",
                    "sha256": "$bundleSha"
                  }
                }
            """.trimIndent()

            val requestedUrls = mutableListOf<String>()
            val okHttp = OkHttpClient.Builder()
                .addInterceptor { chain ->
                    val req = chain.request()
                    val urlStr = req.url.toString()
                    requestedUrls += urlStr
                    val (bodyBytes, mediaType) = when {
                        urlStr == downloadUrl -> bundleZip to "application/zip"
                        urlStr.contains("/api/resources/PetitMeowModels/latest") && urlStr.contains("cdk=valid-cdk") ->
                            resolvedJson.toByteArray(Charsets.UTF_8) to "application/json"

                        urlStr.contains("/api/resources/PetitMeowModels/latest") ->
                            anonJson.toByteArray(Charsets.UTF_8) to "application/json"

                        else -> error("Unexpected URL: $urlStr")
                    }
                    Response.Builder()
                        .request(req)
                        .protocol(Protocol.HTTP_1_1)
                        .code(200)
                        .message("OK")
                        .body(bodyBytes.toResponseBody(mediaType.toMediaType()))
                        .build()
                }
                .build()
            val service = createService(HttpClientHelper(okHttp))

            // 1. 匿名检查：UNIVERSAL 不带 arch 与 cdk，返回 MirrorChyan bundle 候选
            val checkRes = service.checkModelUpdates(
                githubRepository = "huanxin886/PetitMeow",
                channel = UpdateChannel.STABLE,
                baseDir = baseDir,
                source = UpdateSource.MIRRORCHYAN,
                mirrorchyanModelRid = "PetitMeowModels",
                currentVersion = "0.3.11",
            ) as ModelUpdateCheckResult.Ready

            assertEquals(UpdateSource.MIRRORCHYAN, checkRes.report.source)
            val bundle = checkRes.report.mirrorBundle!!
            assertEquals("0.3.12", bundle.version)
            assertEquals("PetitMeowModels", bundle.rid)
            assertEquals(bundleSha, bundle.sha256)
            assertTrue(bundle.isUpdateAvailable)
            assertFalse(bundle.digestMissing)
            assertFalse("UNIVERSAL query must omit arch", requestedUrls.first().contains("arch="))
            assertFalse("Anonymous check must omit cdk", requestedUrls.first().contains("cdk="))

            // 2. 使用 CDK 下载并安装，落盘至 pi/model-hotfix/ 且标记来源为 mirrorchyan
            val idleEntered = AtomicBoolean(false)
            val refreshed = AtomicBoolean(false)
            val installRes = service.downloadAndInstallMirrorModelBundle(
                candidate = bundle,
                currentVersion = "0.3.11",
                channel = UpdateChannel.STABLE,
                mirrorchyanCdk = "valid-cdk",
                baseDir = baseDir,
                policy = ModelHotfixInstallPolicy(currentAgentAbiRev = BuildConfig.PETIT_AGENT_ABI_LAYOUT_REV),
                downloadCacheDir = cacheDir,
                runUnderIdleGate = { block ->
                    idleEntered.set(true)
                    block()
                },
                onInstalledRefresh = { refreshed.set(true) },
            ) as ModelBundleInstallOutcome.Installed

            assertTrue(idleEntered.get())
            assertTrue(refreshed.get())
            assertEquals(listOf("fish_det_int8"), installRes.report.succeeded.map { it.id })
            assertEquals("mirrorchyan", installRes.report.succeeded.single().source)
            assertTrue(installRes.report.failed.isEmpty())
            assertTrue(File(baseDir, "pi/model-hotfix/model/detect/fishing/fish_det_int8.onnx").isFile)
            assertTrue("Temporary downloaded bundle must be cleaned up", cacheDir.listFiles().orEmpty().isEmpty())

            // 3. 当前版本 >= 远端版本时标记为无需更新
            val upToDate = service.checkModelUpdates(
                githubRepository = "huanxin886/PetitMeow",
                channel = UpdateChannel.STABLE,
                baseDir = baseDir,
                source = UpdateSource.MIRRORCHYAN,
                mirrorchyanModelRid = "PetitMeowModels",
                currentVersion = "0.3.12",
            ) as ModelUpdateCheckResult.Ready
            assertFalse(upToDate.report.mirrorBundle!!.isUpdateAvailable)
        }

    @Test
    fun `mirrorchyan model bundle rejects missing cdk missing digest illegal rid and supports optional github fallback`() =
        runTest {
            val baseDir = temp.newFolder("mirror_model_guards")
            val bundleSha = "a".repeat(64)

            // 1. 缺 CDK 必须前置拦截返回 CDK_REQUIRED，绝不发起网络请求
            val noNetRecording = RecordingHttpClientHelper(FakeHttpResponse(200, "{}"))
            val noNetService = createService(noNetRecording.mock)
            val candidate = MirrorChyanModelBundleCandidate(
                version = "0.3.12",
                rid = "PetitMeowModels",
                assetName = "PetitMeowModels-0.3.12.zip",
                downloadUrl = null,
                sha256 = bundleSha,
                isUpdateAvailable = true,
                digestMissing = false,
            )
            val missingCdk = noNetService.downloadAndInstallMirrorModelBundle(
                candidate = candidate,
                currentVersion = "0.3.11",
                mirrorchyanCdk = "   ",
                baseDir = baseDir,
            ) as ModelBundleInstallOutcome.Failed
            assertEquals(UpdateCheckFailure.CDK_REQUIRED, missingCdk.reason)
            assertTrue("Missing CDK must not make HTTP calls", noNetRecording.requests.isEmpty())

            // 2. 缺失 SHA-256 拒装
            val missingDigest = noNetService.downloadAndInstallMirrorModelBundle(
                candidate = candidate.copy(sha256 = null, digestMissing = true),
                currentVersion = "0.3.11",
                mirrorchyanCdk = "test-cdk",
                baseDir = baseDir,
            ) as ModelBundleInstallOutcome.DownloadFailed
            assertEquals(UpdateDownloadFailure.INVALID_DIGEST, missingDigest.failure)

            // 3. 非法 RID 语法必须 fail-closed（即便 allowGitHubFallback = true 也绝不回退或联网）
            for (badRid in listOf("../admin", "..", ".", "foo/bar", "rid?cdk=1")) {
                val res = noNetService.checkModelUpdates(
                    githubRepository = "huanxin886/PetitMeow",
                    baseDir = baseDir,
                    source = UpdateSource.MIRRORCHYAN,
                    mirrorchyanModelRid = badRid,
                    currentVersion = "0.3.11",
                    allowGitHubFallback = true,
                ) as ModelUpdateCheckResult.Failed
                assertEquals("Expected INVALID_RESPONSE for rid=$badRid", UpdateCheckFailure.INVALID_RESPONSE, res.reason)
            }
            assertTrue(noNetRecording.requests.isEmpty())

            // 4. MirrorChyan 8001 RESOURCE_NOT_FOUND：默认直接上报失败；显式开启 allowGitHubFallback 时优雅回退 GitHub 清单
            val mirror8001 = """{"code":8001,"msg":"resource not found"}"""
            val noFallbackService = createService(RecordingHttpClientHelper(FakeHttpResponse(404, mirror8001)).mock)
            val strictFail = noFallbackService.checkModelUpdates(
                githubRepository = "huanxin886/PetitMeow",
                baseDir = baseDir,
                source = UpdateSource.MIRRORCHYAN,
                mirrorchyanModelRid = "UnknownModelsRid",
                currentVersion = "0.3.11",
                allowGitHubFallback = false,
            ) as ModelUpdateCheckResult.Failed
            assertEquals(UpdateCheckFailure.RESOURCE_NOT_FOUND, strictFail.reason)

            val fishBytes = validOnnxBytes("github-fallback-fish")
            val manifest = ModelPackManifest(
                schemaVersion = 1,
                version = "0.3.12",
                minAgentAbiRev = BuildConfig.PETIT_AGENT_ABI_LAYOUT_REV,
                scope = "all",
                models = listOf(
                    ModelPackManifestEntry(
                        id = "fish_det_int8",
                        role = "fish_shadow_detector_int8",
                        group = "fishing",
                        path = "model/detect/fishing/fish_det_int8.onnx",
                        precision = "int8",
                        version = "0.3.12",
                        size = fishBytes.size.toLong(),
                        sha256 = sha256Hex(fishBytes),
                        minAgentAbiRev = BuildConfig.PETIT_AGENT_ABI_LAYOUT_REV,
                    ),
                ),
            )
            val releasesJson = """
                [
                  {
                    "tag_name": "v0.3.12",
                    "prerelease": false,
                    "assets": [
                      {
                        "name": "petitmeow-models-manifest-v0.3.12.json",
                        "state": "uploaded",
                        "browser_download_url": "https://github.com/huanxin886/PetitMeow/releases/download/v0.3.12/petitmeow-models-manifest-v0.3.12.json"
                      }
                    ]
                  }
                ]
            """.trimIndent()
            val fallbackRecording = RecordingHttpClientHelper(
                FakeHttpResponse(404, mirror8001),
                FakeHttpResponse(200, releasesJson),
                FakeHttpResponse(200, AppJson.DefaultEncoded.encodeToString(ModelPackManifest.serializer(), manifest)),
            )
            val fallbackService = createService(fallbackRecording.mock)
            val fallbackReady = fallbackService.checkModelUpdates(
                githubRepository = "huanxin886/PetitMeow",
                baseDir = baseDir,
                source = UpdateSource.MIRRORCHYAN,
                mirrorchyanModelRid = "UnknownModelsRid",
                currentVersion = "0.3.11",
                allowGitHubFallback = true,
            ) as ModelUpdateCheckResult.Ready

            assertEquals(UpdateSource.GITHUB, fallbackReady.report.source)
            assertEquals(null, fallbackReady.report.mirrorBundle)
            assertEquals(listOf("fish_det_int8"), fallbackReady.report.items.map { it.id })
        }
}
