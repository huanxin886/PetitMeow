package com.aliothmoon.maafw.ui.handbook

import androidx.compose.ui.graphics.ImageBitmap
import com.aliothmoon.maafw.cooking.CookingPlanner
import com.aliothmoon.maafw.flower.FlowerCatalog
import com.aliothmoon.maafw.flower.FlowerColorId
import com.aliothmoon.maafw.flower.FlowerFamilyId
import com.aliothmoon.maafw.stats.HarvestCatalog
import com.aliothmoon.maafw.stats.HarvestKind
import io.mockk.mockk
import java.io.ByteArrayInputStream
import java.io.File
import java.util.concurrent.CountDownLatch
import java.util.concurrent.TimeUnit
import java.util.concurrent.atomic.AtomicInteger
import java.util.concurrent.atomic.AtomicLong
import kotlinx.coroutines.async
import kotlinx.coroutines.awaitAll
import kotlinx.coroutines.runBlocking
import okhttp3.Interceptor
import okhttp3.MediaType.Companion.toMediaType
import okhttp3.OkHttpClient
import okhttp3.Protocol
import okhttp3.Response
import okhttp3.ResponseBody.Companion.toResponseBody
import org.junit.Assert.assertEquals
import org.junit.Assert.assertFalse
import org.junit.Assert.assertNotNull
import org.junit.Assert.assertNull
import org.junit.Assert.assertTrue
import org.junit.Rule
import org.junit.Test
import org.junit.rules.TemporaryFolder

class HandbookIconCatalogTest {

    @get:Rule
    val tempFolder = TemporaryFolder()

    private fun locateRepoRoot(): File {
        var dir = File(System.getProperty("user.dir") ?: ".").absoluteFile
        repeat(4) {
            if (File(dir, "app/src/main/assets/data/wiki_icons.json").isFile) return dir
            dir = dir.parentFile ?: return dir
        }
        error("Cannot locate repository root from ${System.getProperty("user.dir")}")
    }

    private fun loadRealCatalog(): HandbookIconCatalog {
        val root = locateRepoRoot()
        val file = File(root, "app/src/main/assets/data/wiki_icons.json")
        assertTrue("wiki_icons.json must exist", file.isFile)
        val rawBytes = file.readBytes()
        assertFalse(
            "wiki_icons.json must be UTF-8 without BOM",
            rawBytes.size >= 3 && rawBytes[0] == 0xEF.toByte() && rawBytes[1] == 0xBB.toByte() && rawBytes[2] == 0xBF.toByte(),
        )
        return HandbookIconCatalog.fromFile(file)
    }

    @Test
    fun `all 317 creatures including 139 fish hit wiki icons at 100 percent`() {
        val root = locateRepoRoot()
        val iconCatalog = loadRealCatalog()
        assertEquals(3651, iconCatalog.iconCount)
        assertEquals(DEFAULT_WIKI_ICON_BASE_URL, iconCatalog.baseUrl)

        val harvestCatalog = HarvestCatalog.fromFile(File(root, "app/src/main/assets/data/harvest_catalog.json"))
        assertEquals(317, harvestCatalog.species.size)
        val fish = harvestCatalog.speciesByKind(HarvestKind.FISH)
        assertEquals(139, fish.size)

        val missingAll = harvestCatalog.species.filter { iconCatalog.resolveIconSpec(it.name) == null }
        assertTrue("All 317 creatures must resolve icons, missing=${missingAll.map { it.name }}", missingAll.isEmpty())

        val missingFish = fish.filter { iconCatalog.resolveIconSpec(it.name) == null }
        assertTrue("All 139 fish must resolve icons, missing=${missingFish.map { it.name }}", missingFish.isEmpty())
    }

    @Test
    fun `accountAvatarPresets are non-empty and 100 percent resolve to valid wiki icon paths`() {
        val iconCatalog = loadRealCatalog()
        val presets = iconCatalog.accountAvatarPresets
        assertTrue("accountAvatarPresets must not be empty", presets.isNotEmpty())
        assertEquals(10, presets.size)
        assertEquals("accountAvatarPresets must not contain duplicates", presets.size, presets.distinct().size)

        val unresolved = presets.filter { iconCatalog.resolveIconSpec(it) == null }
        assertTrue("All accountAvatarPresets must resolve to valid wiki icon paths, missing=$unresolved", unresolved.isEmpty())
        presets.forEach { preset ->
            val spec = iconCatalog.resolveIconSpec(preset)!!
            assertTrue("Preset path must be valid: ${spec.relativePath}", HandbookIconCatalog.isValidRelativePath(spec.relativePath))
            assertTrue("Preset URL must use trusted baseUrl: ${spec.url}", spec.url.startsWith(DEFAULT_WIKI_ICON_BASE_URL))
        }

        // 未命中 paths 的非法预设名应在解析期自动过滤
        val filtered = HandbookIconCatalog.fromJson(
            """
            {
              "baseUrl": "$DEFAULT_WIKI_ICON_BASE_URL",
              "accountAvatarPresets": ["好图标", "不存在的图标", "好图标"],
              "paths": {
                "好图标": "1/1c/oxe3oris4bh9gtz5jk8jso9rj55sih5.png"
              }
            }
            """.trimIndent(),
        )
        assertEquals(listOf("好图标"), filtered.accountAvatarPresets)
    }

    @Test
    fun `all 165 recipes hit wiki icons at 100 percent`() {
        val root = locateRepoRoot()
        val iconCatalog = loadRealCatalog()
        val recipes = CookingPlanner.loadCatalogFromFile(
            File(root, "app/src/main/assets/data/cuisine_recipes.json"),
            File(root, "app/src/main/assets/data/cuisine_unlocks.json"),
        )
        assertEquals(165, recipes.size)

        val missing = recipes.filter { iconCatalog.resolveIconSpec(it.name) == null }
        assertTrue("All 165 recipes must resolve icons, missing=${missing.map { it.name }}", missing.isEmpty())
    }

    @Test
    fun `all 93 flower variants hit wiki icons at 100 percent including special aliases`() {
        val root = locateRepoRoot()
        val iconCatalog = loadRealCatalog()
        val detailsJson = File(root, "app/src/main/assets/data/flower_details.json").readText(Charsets.UTF_8)
        val details = FlowerCatalog.parseFlowerDetails(detailsJson)
        assertEquals(93, details.size)

        val missingByDetailKey = details.keys.filter { iconCatalog.resolveIconSpec(it) == null }
        assertTrue(
            "All 93 flower_details.json keys must resolve icons, missing=$missingByDetailKey",
            missingByDetailKey.isEmpty(),
        )

        var flowerCatalogTotal = 0
        val missingByFlowerHelper = mutableListOf<String>()
        for (family in FlowerCatalog.FAMILIES) {
            for ((color, _) in FlowerCatalog.getFamilyColorTiers(family)) {
                flowerCatalogTotal++
                val colorZh = FlowerCatalog.getFlowerZhColorName(family, color)
                val spec = iconCatalog.resolveFlowerIconSpec(
                    familyId = family.id,
                    familyNameZh = family.zhName,
                    colorId = color.id,
                    colorNameZh = colorZh,
                )
                if (spec == null) {
                    missingByFlowerHelper.add("${family.id}:${color.id}($colorZh${family.zhName})")
                }
            }
        }
        assertEquals(93, flowerCatalogTotal)
        assertTrue("All 93 FlowerCatalog pairs must resolve icons, missing=$missingByFlowerHelper", missingByFlowerHelper.isEmpty())

        // 专项校验已知别名特例：紫罗兰、8 种大花马齿苋、香槟雏菊、去“色”后缀与植物种子回退
        assertEquals("紫罗兰", iconCatalog.resolveIconSpec("紫紫罗兰")?.label)
        assertEquals(
            "紫罗兰",
            iconCatalog.resolveFlowerIconSpec(
                FlowerFamilyId.VIOLET.id,
                FlowerFamilyId.VIOLET.zhName,
                FlowerColorId.PURPLE.id,
                "紫",
            )?.label,
        )
        assertEquals("淡粉雏菊", iconCatalog.resolveIconSpec("香槟雏菊")?.label)
        assertEquals(
            "淡粉雏菊",
            iconCatalog.resolveFlowerIconSpec(
                FlowerFamilyId.DAISY.id,
                FlowerFamilyId.DAISY.zhName,
                FlowerColorId.CHAMPAGNE.id,
                "香槟",
            )?.label,
        )
        for (shortPortulaca in listOf("白马齿苋", "紫马齿苋", "嫣红马齿苋", "炽橙马齿苋", "奶桃马齿苋", "霞粉马齿苋", "绮霞马齿苋", "黄马齿苋")) {
            val resolved = iconCatalog.resolveIconSpec(shortPortulaca)
            assertNotNull("Must resolve $shortPortulaca", resolved)
            assertTrue("Expected 大花马齿苋 target for $shortPortulaca", resolved!!.label.endsWith("大花马齿苋"))
        }
        assertEquals("白百合", iconCatalog.resolveIconSpec("白色百合")?.label)
        assertEquals("银杏树种子", iconCatalog.resolveIconSpec("银杏树")?.label)
        assertEquals("蓝鳍金枪鱼", iconCatalog.resolveIconSpec("海鱼")?.label)
        assertEquals("平菇", iconCatalog.resolveIconSpec("蘑菇")?.label)
    }

    @Test
    fun `invalid or malicious relative paths and hosts are strictly rejected`() {
        val badPaths = listOf(
            "",
            "../a/bc/evil.png",
            "a/bc/../../etc/passwd.png",
            "http://evil.example/a/bc/x.png",
            "https://patchwiki.biligame.com/images/xbgd/1/1c/abc.png",
            "1/1c/vector.svg",
            "1/1c/script.html",
            "A/1c/uppercase_hex.png",
            "1\\1c\\backslash.png",
            "1/1c/" + "a".repeat(130) + ".png",
            "1/1c/space name.png",
        )
        for (bad in badPaths) {
            assertFalse("Invalid path must be rejected: $bad", HandbookIconCatalog.isValidRelativePath(bad))
        }

        val goodPaths = listOf(
            "1/1c/oxe3oris4bh9gtz5jk8jso9rj55sih5.png",
            "a/0f/sample_icon-01.webp",
            "9/fe/item.jpg",
            "9/fe/item.jpeg",
        )
        for (good in goodPaths) {
            assertTrue("Valid path must pass: $good", HandbookIconCatalog.isValidRelativePath(good))
        }

        // 注入非法 baseUrl 与非法路径的 JSON：非法条目必须全部丢弃，baseUrl 必须回落到可信 HTTPS 域名
        val tamperedJson = """
            {
              "baseUrl": "http://127.0.0.1:8080/ssrf/",
              "paths": {
                "badTraversal": "../1/1c/abc.png",
                "badHttp": "http://evil.test/1/1c/abc.png",
                "badSvg": "1/1c/evil.svg",
                "badLong": "1/1c/${"x".repeat(140)}.png",
                "goodItem": "1/1c/oxe3oris4bh9gtz5jk8jso9rj55sih5.png"
              }
            }
        """.trimIndent()
        val catalog = HandbookIconCatalog.fromJson(tamperedJson)
        assertEquals(DEFAULT_WIKI_ICON_BASE_URL, catalog.baseUrl)
        assertEquals(1, catalog.iconCount)
        assertNull(catalog.resolveIconSpec("badTraversal"))
        assertNull(catalog.resolveIconSpec("badHttp"))
        assertNull(catalog.resolveIconSpec("badSvg"))
        assertNull(catalog.resolveIconSpec("badLong"))
        assertEquals(
            "${DEFAULT_WIKI_ICON_BASE_URL}1/1c/oxe3oris4bh9gtz5jk8jso9rj55sih5.png",
            catalog.resolveIconSpec("goodItem")?.url,
        )
    }

    @Test
    fun `flat json with separate aliases json is supported`() {
        val flatJson = """{"白百合":"1/1c/oxe3oris4bh9gtz5jk8jso9rj55sih5.png"}"""
        val aliasesJson = """{"百合":"白百合"}"""
        val catalog = HandbookIconCatalog.fromJson(flatJson, aliasesJson)
        assertEquals("白百合", catalog.resolveIconSpec("百合")?.label)
    }

    @Test
    fun `icon cache validates image magic, deduplicates concurrent loads, caches disk, and applies negative cache`() = runBlocking {
        // 魔数校验：仅放行 PNG/JPEG/WEBP
        val validPng = byteArrayOf(
            0x89.toByte(), 0x50, 0x4E, 0x47, 0x0D, 0x0A, 0x1A, 0x0A,
            0x00, 0x00, 0x00, 0x0D,
        )
        val validJpeg = byteArrayOf(0xFF.toByte(), 0xD8.toByte(), 0xFF.toByte(), 0xE0.toByte())
        val validWebp = "RIFF\u0000\u0000\u0000\u0000WEBP".toByteArray(Charsets.ISO_8859_1)
        val invalidHtml = "<html>blocked</html>".toByteArray(Charsets.UTF_8)
        val invalidSvg = "<svg></svg>".toByteArray(Charsets.UTF_8)
        assertTrue(HandbookIconCache.isSupportedImageMagic(validPng))
        assertTrue(HandbookIconCache.isSupportedImageMagic(validJpeg))
        assertTrue(HandbookIconCache.isSupportedImageMagic(validWebp))
        assertFalse(HandbookIconCache.isSupportedImageMagic(invalidHtml))
        assertFalse(HandbookIconCache.isSupportedImageMagic(invalidSvg))

        // 响应体大小上限校验
        assertNull(HandbookIconCache.readBoundedBytes(ByteArrayInputStream(ByteArray(32)), maxBytes = 16))
        assertEquals(16, HandbookIconCache.readBoundedBytes(ByteArrayInputStream(ByteArray(16)), maxBytes = 16)?.size)

        val now = AtomicLong(1_000_000L)
        val networkCalls = AtomicInteger(0)
        val sawRefererHeader = AtomicInteger(0)
        val gate = CountDownLatch(1)
        val fakeBitmap = mockk<ImageBitmap>(relaxed = true)

        val client = OkHttpClient.Builder()
            .addInterceptor(
                Interceptor { chain ->
                    val req = chain.request()
                    if (req.header("Referer") != null) sawRefererHeader.incrementAndGet()
                    networkCalls.incrementAndGet()
                    gate.await(2, TimeUnit.SECONDS)
                    val path = req.url.encodedPath
                    val (code, bodyBytes) = when {
                        path.endsWith("good.png") -> 200 to validPng
                        path.endsWith("bad_html.png") -> 200 to invalidHtml
                        else -> 404 to ByteArray(0)
                    }
                    Response.Builder()
                        .request(req)
                        .protocol(Protocol.HTTP_1_1)
                        .code(code)
                        .message("test")
                        .body(bodyBytes.toResponseBody("application/octet-stream".toMediaType()))
                        .build()
                },
            )
            .build()

        val cacheDir = tempFolder.newFolder("wiki_icons")
        val cache = HandbookIconCache(
            cacheDir = cacheDir,
            httpClientProvider = { client },
            imageDecoder = { bytes -> if (HandbookIconCache.isSupportedImageMagic(bytes)) fakeBitmap else null },
            clockMillis = { now.get() },
        )

        val goodSpec = HandbookIconSpec(
            label = "测试鱼",
            relativePath = "1/1c/good.png",
            url = "${DEFAULT_WIKI_ICON_BASE_URL}1/1c/good.png",
        )
        // 并发请求去重：3 个协程同时拉取同一个图标仅触发 1 次网络请求
        val jobs = (1..3).map { async { cache.load(goodSpec) } }
        gate.countDown()
        val results = jobs.awaitAll()
        assertTrue(results.all { it === fakeBitmap })
        assertEquals(1, networkCalls.get())
        assertEquals(0, sawRefererHeader.get())

        // 清空内存缓存后应命中磁盘缓存，不再发起网络请求
        cache.clearMemoryCache()
        assertNull(cache.getFromMemory(goodSpec))
        val fromDisk = cache.load(goodSpec)
        assertTrue(fromDisk === fakeBitmap)
        assertEquals(1, networkCalls.get())

        // 非图片魔数响应被拒绝且写入短暂负缓存（60s 内不重复发起网络请求）
        val htmlSpec = HandbookIconSpec(
            label = "异常响应",
            relativePath = "2/2b/bad_html.png",
            url = "${DEFAULT_WIKI_ICON_BASE_URL}2/2b/bad_html.png",
        )
        assertNull(cache.load(htmlSpec))
        assertEquals(2, networkCalls.get())
        assertNull(cache.load(htmlSpec))
        assertEquals("Negative cache should short-circuit within 60s", 2, networkCalls.get())
        now.addAndGet(HandbookIconCache.NEGATIVE_CACHE_TTL_MILLIS + 1L)
        assertNull(cache.load(htmlSpec))
        assertEquals("Expired negative cache should allow retry", 3, networkCalls.get())
    }

    @Test
    fun `icon cache disables automatic redirects, blocks non-whitelisted or plaintext redirects, and allows at most one safe https hop`() = runBlocking {
        // 默认客户端必须关闭自动重定向并保留系统代理（proxy == null）
        val defaultClient = HandbookIconCache.createDefaultHttpClient()
        assertFalse("followRedirects must be false", defaultClient.followRedirects)
        assertFalse("followSslRedirects must be false", defaultClient.followSslRedirects)
        assertNull("System HTTP proxy must not be overridden", defaultClient.proxy)

        HandbookIconCatalog.clearAssetCacheForTest()
        assertNull(HandbookIconCatalog.cachedOrNull())

        val validPng = byteArrayOf(
            0x89.toByte(), 0x50, 0x4E, 0x47, 0x0D, 0x0A, 0x1A, 0x0A,
            0x00, 0x00, 0x00, 0x0D,
        )
        val fakeBitmap = mockk<ImageBitmap>(relaxed = true)
        val requestedUrls = mutableListOf<String>()

        val client = OkHttpClient.Builder()
            .followRedirects(false)
            .followSslRedirects(false)
            .addInterceptor(
                Interceptor { chain ->
                    val req = chain.request()
                    val url = req.url.toString()
                    synchronized(requestedUrls) { requestedUrls.add(url) }
                    val path = req.url.encodedPath
                    val builder = Response.Builder()
                        .request(req)
                        .protocol(Protocol.HTTP_1_1)
                        .message("test")
                    when {
                        path.endsWith("to_evil.png") -> builder
                            .code(302)
                            .header("Location", "https://evil.example/steal.png")
                            .body(ByteArray(0).toResponseBody("text/plain".toMediaType()))
                            .build()
                        path.endsWith("to_http.png") -> builder
                            .code(302)
                            .header("Location", "http://patchwiki.biligame.com/images/xbgd/1/1c/final.png")
                            .body(ByteArray(0).toResponseBody("text/plain".toMediaType()))
                            .build()
                        path.endsWith("safe_hop1.png") -> builder
                            .code(307)
                            .header("Location", "/images/xbgd/1/1c/final.png")
                            .body(ByteArray(0).toResponseBody("text/plain".toMediaType()))
                            .build()
                        path.endsWith("chain_hop1.png") -> builder
                            .code(301)
                            .header("Location", "${DEFAULT_WIKI_ICON_BASE_URL}1/1c/chain_hop2.png")
                            .body(ByteArray(0).toResponseBody("text/plain".toMediaType()))
                            .build()
                        path.endsWith("chain_hop2.png") -> builder
                            .code(308)
                            .header("Location", "${DEFAULT_WIKI_ICON_BASE_URL}1/1c/final.png")
                            .body(ByteArray(0).toResponseBody("text/plain".toMediaType()))
                            .build()
                        path.endsWith("final.png") -> builder
                            .code(200)
                            .body(validPng.toResponseBody("image/png".toMediaType()))
                            .build()
                        else -> builder
                            .code(404)
                            .body(ByteArray(0).toResponseBody("text/plain".toMediaType()))
                            .build()
                    }
                },
            )
            .build()

        val cache = HandbookIconCache(
            cacheDir = tempFolder.newFolder("wiki_icons_redirect"),
            httpClientProvider = { client },
            imageDecoder = { bytes -> if (HandbookIconCache.isSupportedImageMagic(bytes)) fakeBitmap else null },
        )

        // 1. 302 跳转到非白名单域名 -> 严禁跟随
        requestedUrls.clear()
        val evilResult = cache.load(
            HandbookIconSpec("evil", "1/1c/to_evil.png", "${DEFAULT_WIKI_ICON_BASE_URL}1/1c/to_evil.png"),
        )
        assertNull(evilResult)
        assertEquals(1, requestedUrls.size)
        assertTrue(requestedUrls.none { it.contains("evil.example") })

        // 2. 302 降级为明文 HTTP -> 严禁跟随
        requestedUrls.clear()
        val httpDowngradeResult = cache.load(
            HandbookIconSpec("http", "1/1c/to_http.png", "${DEFAULT_WIKI_ICON_BASE_URL}1/1c/to_http.png"),
        )
        assertNull(httpDowngradeResult)
        assertEquals(1, requestedUrls.size)
        assertTrue(requestedUrls.none { it.startsWith("http://") })

        // 3. 307 同白名单 HTTPS 1 跳安全跟随 -> 允许加载
        requestedUrls.clear()
        val safeHopResult = cache.load(
            HandbookIconSpec("safe", "1/1c/safe_hop1.png", "${DEFAULT_WIKI_ICON_BASE_URL}1/1c/safe_hop1.png"),
        )
        assertTrue(safeHopResult === fakeBitmap)
        assertEquals(2, requestedUrls.size)
        assertEquals("${DEFAULT_WIKI_ICON_BASE_URL}1/1c/final.png", requestedUrls[1])

        // 4. 超过 1 跳重定向链 -> 直接拒绝（不得发起第 3 次请求）
        requestedUrls.clear()
        val multiHopResult = cache.load(
            HandbookIconSpec("chain", "1/1c/chain_hop1.png", "${DEFAULT_WIKI_ICON_BASE_URL}1/1c/chain_hop1.png"),
        )
        assertNull(multiHopResult)
        assertEquals(2, requestedUrls.size)
        assertTrue(requestedUrls.none { it.endsWith("final.png") })
    }
}
