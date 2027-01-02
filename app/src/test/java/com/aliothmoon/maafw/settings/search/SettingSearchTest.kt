package com.aliothmoon.maafw.settings.search

import com.aliothmoon.maafw.diagnostics.HelpErrorEntry
import com.aliothmoon.maafw.diagnostics.HelpErrorLocaleCopy
import com.aliothmoon.maafw.diagnostics.HelpIndexDocument
import com.aliothmoon.maafw.diagnostics.HelpIndexRepository
import com.aliothmoon.maafw.diagnostics.HelpSceneEntry
import com.aliothmoon.maafw.diagnostics.HelpSceneLocaleCopy
import com.aliothmoon.maafw.diagnostics.WorkbenchHelpEntry
import com.aliothmoon.maafw.diagnostics.WorkbenchHelpLocaleCopy
import com.aliothmoon.maafw.domain.OptionEditorState
import com.aliothmoon.maafw.domain.OptionKind
import com.aliothmoon.maafw.domain.OptionSectionState
import com.aliothmoon.maafw.i18n.UiText
import com.aliothmoon.maafw.project.DirectoryProjectSource
import com.aliothmoon.maafw.project.ProjectLoadResult
import com.aliothmoon.maafw.project.ProjectLoader
import com.aliothmoon.maafw.ui.options.OPTION_DESC_COLLAPSE_THRESHOLD
import com.aliothmoon.maafw.ui.options.extractOptionDescriptionSummary
import com.aliothmoon.maafw.ui.options.shouldCollapseOptionDescription
import org.junit.Assert.assertEquals
import org.junit.Assert.assertFalse
import org.junit.Assert.assertNotNull
import org.junit.Assert.assertNull
import org.junit.Assert.assertSame
import org.junit.Assert.assertTrue
import org.junit.Test
import java.io.File

class SettingSearchTest {

    // ── 匹配 ────────────────────────────────────────────────────────

    private val dummyLocation = SettingLocation.Section("s", UiText.Verbatim("S"))

    private fun searchable(title: String, keywords: String = "", path: String = "") = SearchableSetting(
        entry = SettingSearchEntry(UiText.Verbatim(title), dummyLocation, anchor = title),
        title = title,
        description = "",
        keywords = keywords,
        path = path,
    )

    @Test
    fun `blank query matches nothing`() {
        assertEquals(emptyList<SearchableSetting>(), SettingSearchMatcher.filter(listOf(searchable("主题")), "  "))
    }

    @Test
    fun `every token must hit title keywords or path`() {
        val theme = searchable("主题", keywords = "深色 夜间")
        val language = searchable("语言", path = "显示设置")

        assertEquals(listOf(theme), SettingSearchMatcher.filter(listOf(theme, language), "深色"))
        assertEquals(listOf(language), SettingSearchMatcher.filter(listOf(theme, language), "显示 语言"))
        assertEquals(emptyList<SearchableSetting>(), SettingSearchMatcher.filter(listOf(theme, language), "深色 语言"))
    }

    @Test
    fun `title hits rank before keyword hits and keep index order otherwise`() {
        val viaKeyword = searchable("外观", keywords = "主题")
        val second = searchable("主题风格")
        val first = searchable("主题")

        assertEquals(
            listOf(second, first, viaKeyword),
            SettingSearchMatcher.filter(listOf(viaKeyword, second, first), "主题"),
        )
    }

    @Test
    fun `matching ignores case`() {
        val shizuku = searchable("启动模式", keywords = "Shizuku Root")

        assertEquals(listOf(shizuku), SettingSearchMatcher.filter(listOf(shizuku), "shizuku"))
    }

    // ── 请求 ────────────────────────────────────────────────────────

    private val entry = SettingSearchIndex.staticEntries.first()

    @Test
    fun `a request goes stale after its ttl`() {
        val request = SettingSearchRequest(entry, requestedAtMs = 1_000)

        assertTrue(request.isFresh(nowMs = 1_000 + SettingSearchRequest.TTL_MS))
        assertFalse(request.isFresh(nowMs = 1_001 + SettingSearchRequest.TTL_MS))
    }

    @Test
    fun `consuming an old request keeps a newer one`() {
        var now = 0L
        val navigator = SettingSearchNavigator(clock = { now })
        navigator.request(entry)
        val old = navigator.pending.value!!
        now = 10
        navigator.request(entry)
        val newer = navigator.pending.value!!

        navigator.consume(old)
        assertSame(newer, navigator.pending.value)

        navigator.consume(newer)
        assertNull(navigator.pending.value)
    }

    // ── PI 选项 ─────────────────────────────────────────────────────

    private fun option(name: String, depth: Int = 0, label: String = name) = OptionEditorState(
        name = name,
        label = label,
        description = null,
        kind = OptionKind.Switch,
        depth = depth,
        value = null,
        cases = emptyList(),
        inputs = emptyList(),
    )

    @Test
    fun `project entries cover top level options and skip children`() {
        val section = OptionSectionState(
            name = "combat",
            label = "战斗",
            description = null,
            icon = null,
            defaultExpand = false,
            options = listOf(option("auto"), option("auto_child", depth = 1)),
        )
        val entries = SettingSearchIndex.projectEntries(
            sections = listOf(section),
            globalOptions = listOf(option("auto"), option("loose")),
            resourceOptions = listOf(option("server")),
            controllerOptions = emptyList(),
        )

        assertEquals(
            listOf(
                SettingAnchors.projectOption(SettingsSections.projectSection("combat"), "auto"),
                SettingAnchors.projectOption(SettingsSections.PI_GLOBAL, "loose"),
                SettingAnchors.projectOption(SettingsSections.PI_RESOURCE, "server"),
            ),
            entries.map { it.anchor },
        )
        // 进了分区的落在分区卡上，没进的落「任务设置」兜底卡
        assertEquals(
            listOf(
                SettingsSections.projectSection("combat"),
                SettingsSections.PI_GLOBAL,
                SettingsSections.PI_RESOURCE,
            ),
            entries.map { (it.location as SettingLocation.Section).sectionKey },
        )
    }

    @Test
    fun `an option shared by two sections gets one anchor per section`() {
        fun section(name: String) = OptionSectionState(
            name = name,
            label = name,
            description = null,
            icon = null,
            defaultExpand = false,
            options = listOf(option("auto")),
        )
        val entries = SettingSearchIndex.projectEntries(
            sections = listOf(section("combat"), section("daily")),
            globalOptions = listOf(option("auto")),
            resourceOptions = emptyList(),
            controllerOptions = emptyList(),
        )

        assertEquals(
            listOf(
                SettingAnchors.projectOption(SettingsSections.projectSection("combat"), "auto"),
                SettingAnchors.projectOption(SettingsSections.projectSection("daily"), "auto"),
            ),
            entries.map { it.anchor },
        )
    }

    @Test
    fun `blank project label falls back to the option name`() {
        val entries = SettingSearchIndex.projectEntries(
            sections = emptyList(),
            globalOptions = listOf(option("raw_name", label = " ")),
            resourceOptions = emptyList(),
            controllerOptions = emptyList(),
        )

        assertEquals(UiText.Verbatim("raw_name"), entries.single().title)
    }

    // ── 索引与界面的契约：没有代码生成，靠扫源码兜住 ─────────────────

    private val mainSources: String by lazy {
        File("src/main/java").walkTopDown()
            .filter { it.isFile && it.extension == "kt" }
            .joinToString("\n") { it.readText() }
    }

    /** SettingAnchors 里 const val 的「常量名 → 值」；函数生成的 PI 锚点不在这里 */
    private val anchorConstants: Map<String, String> by lazy {
        SettingAnchors::class.java.declaredFields
            .filter { it.type == String::class.java && java.lang.reflect.Modifier.isStatic(it.modifiers) }
            .associate { it.name to it.get(null) as String }
    }

    @Test
    fun `every anchor constant is attached to a target in the ui`() {
        val missing = anchorConstants.keys.filterNot { "SettingSearchTarget(SettingAnchors.$it)" in mainSources }

        assertEquals("anchors without a SettingSearchTarget", emptyList<String>(), missing)
    }

    @Test
    fun `every static entry points at a declared anchor`() {
        val declared = anchorConstants.values.toSet()
        val unknown = SettingSearchIndex.staticEntries.map { it.anchor }.filterNot { it in declared }

        assertEquals(emptyList<String>(), unknown)
    }

    @Test
    fun `every section a static entry lands in reveals itself`() {
        val sectionFields = SettingsSections::class.java.declaredFields
            .filter { it.type == String::class.java && java.lang.reflect.Modifier.isStatic(it.modifiers) }
            .associate { it.get(null) as String to it.name }
        val missing = SettingSearchIndex.staticEntries
            .mapNotNull { (it.location as? SettingLocation.Section)?.sectionKey }
            .distinct()
            .filterNot { key -> "sectionRevealToken(SettingsSections.${sectionFields[key]})" in mainSources }

        assertEquals("sections without a revealToken", emptyList<String>(), missing)
    }

    @Test
    fun `project option anchors are wired for every scope`() {
        listOf("PI_GLOBAL", "PI_RESOURCE", "PI_CONTROLLER").forEach { scope ->
            assertTrue(scope, "SettingAnchors.projectOption(SettingsSections.$scope, it.name)" in mainSources)
            assertTrue(scope, "sectionRevealToken(SettingsSections.$scope)" in mainSources)
        }
        assertTrue("sectionRevealToken(SettingsSections.projectSection(section.name))" in mainSources)
        assertTrue(
            "SettingAnchors.projectOption(SettingsSections.projectSection(section.name), it.name)" in mainSources,
        )
    }

    /** 整张卡自己就是锚点、又默认收起的首页卡：不跟着展开，定位过去只闪一下标题 */
    @Test
    fun `collapsed home cards reveal themselves`() {
        listOf("RESOURCE", "CONTROLLER").forEach { anchor ->
            assertTrue(anchor, "anchorRevealToken(SettingAnchors.$anchor)" in mainSources)
        }
    }

    @Test
    fun `static entry titles are unique`() {
        val titles = SettingSearchIndex.staticEntries.map { it.title }

        assertEquals(titles.size, titles.toSet().size)
    }

    @Test
    fun `theme style search keywords include Arc and Classic without retired style names`() {
        assertTrue(
            "THEME_STYLE must remain indexed in staticEntries",
            SettingSearchIndex.staticEntries.any { it.anchor == SettingAnchors.THEME_STYLE },
        )
        val zhXml = File("src/main/res/values/strings.xml").readText(Charsets.UTF_8)
        val enXml = File("src/main/res/values-en/strings.xml").readText(Charsets.UTF_8)
        val zhKeywords = Regex("""<string name="ui_style_search_keywords">([^<]+)</string>""")
            .find(zhXml)?.groupValues?.get(1).orEmpty()
        val enKeywords = Regex("""<string name="ui_style_search_keywords">([^<]+)</string>""")
            .find(enXml)?.groupValues?.get(1).orEmpty()

        assertTrue("zh keywords must include Arc", zhKeywords.contains("Arc", ignoreCase = true))
        assertTrue("zh keywords must include 原生星布", zhKeywords.contains("原生星布"))
        assertTrue("en keywords must include Arc Studio", enKeywords.contains("Arc Studio", ignoreCase = true))
        assertTrue("en keywords must include Classic", enKeywords.contains("Classic", ignoreCase = true))

        val retiredNames = listOf("Semi", "Cupertino", "Material Expressive", "Linear Studio")
        for (retired in retiredNames) {
            assertFalse("zh keywords must not contain retired name $retired", zhKeywords.contains(retired, ignoreCase = true))
            assertFalse("en keywords must not contain retired name $retired", enKeywords.contains(retired, ignoreCase = true))
        }
    }

    @Test
    fun `experimental fish det lut entry is indexed and reveals its drawer`() {
        val lutEntry = SettingSearchIndex.staticEntries.singleOrNull { it.anchor == SettingAnchors.FISH_DET_LUT }
        assertTrue("FISH_DET_LUT must be indexed in staticEntries", lutEntry != null)
        assertEquals(
            SettingsSections.EXPERIMENTAL,
            (lutEntry!!.location as SettingLocation.Section).sectionKey,
        )
        assertTrue(
            "FISH_DET_LUT drawer must auto-expand on anchor reveal",
            "anchorRevealToken(SettingAnchors.FISH_DET_LUT)" in mainSources,
        )
        val expTasksEntry = SettingSearchIndex.staticEntries.singleOrNull { it.anchor == SettingAnchors.EXPERIMENTAL_TASKS }
        assertTrue("EXPERIMENTAL_TASKS must be indexed in staticEntries", expTasksEntry != null)
        assertEquals(
            SettingsSections.EXPERIMENTAL,
            (expTasksEntry!!.location as SettingLocation.Section).sectionKey,
        )
    }

    @Test
    fun `reorganized settings sections map anchors to expected categories`() {
        fun sectionOf(anchor: String): String =
            (SettingSearchIndex.staticEntries.single { it.anchor == anchor }.location as SettingLocation.Section).sectionKey

        assertEquals(SettingsSections.OTHER, sectionOf(SettingAnchors.VOLUME_ESTOP))
        assertEquals(SettingsSections.DURATION, sectionOf(SettingAnchors.DURATION_LIMIT))
        assertEquals(SettingsSections.DURATION, sectionOf(SettingAnchors.CONTINUE_ON_FAILURE))
        assertEquals(SettingsSections.DURATION, sectionOf(SettingAnchors.SKIP_START_APP_WHEN_IN_WORLD))
        assertEquals(SettingsSections.DURATION, sectionOf(SettingAnchors.AUTO_RELAUNCH_RECOVERY))
        assertEquals(SettingsSections.DURATION, sectionOf(SettingAnchors.AUTO_RELAUNCH_ON_UNEXPECTED_FAILURE))
        assertEquals(SettingsSections.DURATION, sectionOf(SettingAnchors.AUTO_RELAUNCH_RESET_ON_RECOVERY))
        assertTrue(
            "AUTO_RELAUNCH_RESET_ON_RECOVERY sub-config must auto-expand on anchor reveal",
            "anchorRevealToken(SettingAnchors.AUTO_RELAUNCH_RESET_ON_RECOVERY)" in mainSources,
        )
        assertEquals(SettingsSections.TOOLS, sectionOf(SettingAnchors.FISHING_STATS))
        assertEquals(SettingsSections.TOOLS, sectionOf(SettingAnchors.MULTI_ACCOUNT_STATS))
        assertEquals(SettingsSections.TOOLS, sectionOf(SettingAnchors.FLOWER_WORKBENCH))
        assertEquals(SettingsSections.TOOLS, sectionOf(SettingAnchors.RECIPE_WORKBENCH))
        assertEquals(SettingsSections.TOOLS, sectionOf(SettingAnchors.REDEEM_CODES))
        assertEquals(SettingsSections.BACKUP, sectionOf(SettingAnchors.AUTO_CHECK_UPDATE))
        assertEquals(SettingsSections.BACKUP, sectionOf(SettingAnchors.AUTO_DOWNLOAD_UPDATE))
        assertEquals(SettingsSections.BACKUP, sectionOf(SettingAnchors.RESET_ALL_DEFAULTS))
    }

    @Test
    fun `disable live preview entry is migrated to TasksQuickOptions with BACKGROUND_MODE condition`() {
        val disableEntry = SettingSearchIndex.staticEntries.singleOrNull {
            it.anchor == SettingAnchors.DISABLE_LIVE_PREVIEW
        }
        assertTrue("DISABLE_LIVE_PREVIEW must be indexed in staticEntries", disableEntry != null)
        assertEquals(SettingLocation.TasksQuickOptions, disableEntry!!.location)
        assertEquals(SearchCondition.BACKGROUND_MODE, disableEntry.condition)

        val quickBarSrc = File("src/main/java/com/aliothmoon/maafw/ui/tasks/TasksRunnerBar.kt").readText(Charsets.UTF_8)
        val expSrc = File("src/main/java/com/aliothmoon/maafw/ui/settings/ExperimentalSettingsSection.kt").readText(Charsets.UTF_8)
        assertTrue(
            "TasksRunnerBar must host SettingSearchTarget(SettingAnchors.DISABLE_LIVE_PREVIEW)",
            "SettingSearchTarget(SettingAnchors.DISABLE_LIVE_PREVIEW)" in quickBarSrc,
        )
        assertFalse(
            "ExperimentalSettingsSection must no longer host DISABLE_LIVE_PREVIEW",
            "SettingAnchors.DISABLE_LIVE_PREVIEW" in expSrc,
        )

        val zhXml = File("src/main/res/values/strings.xml").readText(Charsets.UTF_8)
        val enXml = File("src/main/res/values-en/strings.xml").readText(Charsets.UTF_8)
        val zhBanner = Regex("""<string name="preview_disabled_banner_title">([^<]+)</string>""")
            .find(zhXml)?.groupValues?.get(1).orEmpty()
        val enBanner = Regex("""<string name="preview_disabled_banner_title">([^<]+)</string>""")
            .find(enXml)?.groupValues?.get(1).orEmpty()
        assertTrue("zh banner title should be non-empty", zhBanner.isNotBlank())
        assertTrue("en banner title should be non-empty", enBanner.isNotBlank())
        assertFalse("zh banner title must drop 实验性 suffix", zhBanner.contains("实验性"))
        assertFalse("en banner title must drop Experimental suffix", enBanner.contains("Experimental", ignoreCase = true))
    }

    // ── P2 统一动态搜索、拼音匹配、五分类聚合与长选项描述摘要 ──────────

    private fun locateRepoPiRoot(): File {
        val candidates = listOf(File("../resource"), File("resource"))
        return candidates.first { File(it, "interface.json").isFile }
    }

    private fun resolveForTest(entry: SettingSearchEntry): SearchableSetting {
        fun UiText?.toTestString(): String = when (this) {
            null, UiText.Empty -> ""
            is UiText.Verbatim -> value
            is UiText.Resource -> "res:$resId"
            is UiText.Plural -> "plural:$resId:$count"
            is UiText.Joined -> parts.joinToString(separator.toTestString()) { it.toTestString() }
        }
        return SearchableSetting(
            entry = entry,
            title = entry.title.toTestString(),
            description = entry.description.toTestString(),
            keywords = entry.keywords.toTestString(),
            path = entry.location.path.joinToString(" › ") { it.toTestString() },
        )
    }

    @Test
    fun `SettingAnchors stays strictly static with zero dynamic anchor constants`() {
        assertEquals(77, anchorConstants.size)
        val forbiddenPrefixes = listOf("TASK_", "OPTION_", "ERROR_", "WORKBENCH_", "HELP_SCENE_")
        for (name in anchorConstants.keys) {
            for (prefix in forbiddenPrefixes) {
                assertFalse("Dynamic anchor constant $name must not be declared in SettingAnchors", name.startsWith(prefix))
            }
        }
    }

    @Test
    fun `dynamic entries cover 100 percent of repo tasks options and error codes`() {
        val piRoot = locateRepoPiRoot()
        val ready = ProjectLoader(DirectoryProjectSource(piRoot)).load() as ProjectLoadResult.Ready
        val project = ready.definition
        HelpIndexRepository.clearCacheForTest()
        val helpIndex = HelpIndexRepository.load(piRoot)
        assertNotNull("Expected repo help_index.json", helpIndex)

        val dynamic = SettingSearchIndex.dynamicEntries(
            project = project,
            helpIndex = helpIndex,
            isEnglish = false,
        )

        val taskEntries = dynamic.filter { it.location is SettingLocation.TaskDetail }
        val taskOptEntries = dynamic.filter { it.location is SettingLocation.TaskOption }
        val globalChildEntries = dynamic.filter { it.location is SettingLocation.Section }
        val errorEntries = dynamic.filter { it.location is SettingLocation.ErrorCodeCard }

        assertEquals(65, taskEntries.size)
        assertEquals(project.tasks.map { it.name }.toSet(), taskEntries.map { (it.location as SettingLocation.TaskDetail).taskName }.toSet())

        // 覆盖全部 443 项 PI 选项（顶层全局选项 + 全局条件子项 + 全部任务直属与条件子选项 = 100%）
        val coveredOptionNames = buildSet {
            addAll(project.globalOptionNames)
            globalChildEntries.forEach { entry ->
                val kw = (entry.keywords as? UiText.Verbatim)?.value.orEmpty()
                kw.split(' ').firstOrNull()?.takeIf(String::isNotBlank)?.let(::add)
            }
            taskOptEntries.forEach { add((it.location as SettingLocation.TaskOption).optionName) }
        }
        assertEquals(
            "Dynamic + global search index must cover 100% of project options",
            project.options.keys,
            coveredOptionNames,
        )

        assertEquals(helpIndex!!.errors.size, errorEntries.size)
        assertTrue("Expected at least 125 error codes", errorEntries.size >= 125)
    }

    @Test
    fun `matcher ranks exact id and error code first and supports pinyin initials and 5 categories`() {
        val sampleHelp = HelpIndexDocument(
            errors = listOf(
                HelpErrorEntry(
                    code = "GUARD_TOOL_BROKEN",
                    domain = "cross_end",
                    zh = HelpErrorLocaleCopy(title = "工具耐久耗尽", cause = "工具已损坏需要修理"),
                    en = HelpErrorLocaleCopy(title = "Tool durability depleted", cause = "Repair tool in game"),
                ),
            ),
            workbenches = listOf(
                WorkbenchHelpEntry(
                    id = "aggregator",
                    docSlug = "manual",
                    zh = WorkbenchHelpLocaleCopy(title = "多服广场聚合工作台", summary = "跨服市场与路线聚合"),
                    en = WorkbenchHelpLocaleCopy(title = "Multi-server Plaza Hub", summary = "Cross-server bazaar hub"),
                ),
            ),
            helpScenes = listOf(
                HelpSceneEntry(
                    id = "quick_start",
                    docSlug = "quick-start",
                    zh = HelpSceneLocaleCopy(title = "90 秒快速上手", summary = "首次授权与三后端选择"),
                    en = HelpSceneLocaleCopy(title = "90s Quick Start", summary = "First-run backend setup"),
                ),
            ),
        )

        val entries = listOf(
            SettingSearchEntry(
                title = UiText.Verbatim("主题风格"),
                location = dummyLocation,
                anchor = "static.theme",
            ),
            SettingSearchEntry(
                title = UiText.Verbatim("定点钓鱼"),
                location = SettingLocation.TaskDetail("PetitFixedFishing"),
                anchor = SettingAnchors.taskDetail("PetitFixedFishing"),
                keywords = UiText.Verbatim("PetitFixedFishing fishing"),
            ),
            SettingSearchEntry(
                title = UiText.Verbatim("抛竿策略"),
                location = SettingLocation.TaskOption("PetitFixedFishing", "Fishing_CastStrategy"),
                anchor = SettingAnchors.taskOption("PetitFixedFishing", "Fishing_CastStrategy"),
                keywords = UiText.Verbatim("Fishing_CastStrategy v040_adaptive"),
            ),
        ) + SettingSearchIndex.errorCodeEntries(sampleHelp, isEnglish = false) +
            SettingSearchIndex.workbenchAndSceneEntries(sampleHelp, isEnglish = false)

        val searchables = entries.map(::resolveForTest)

        // 1) 精确错误码命中置顶
        val errHits = SettingSearchMatcher.filter(searchables, "GUARD_TOOL_BROKEN")
        assertEquals(1, errHits.size)
        assertEquals(SettingLocation.ErrorCodeCard::class, errHits.single().entry.location::class)

        // 2) 精确任务 ID 与选项 ID 命中
        val taskHits = SettingSearchMatcher.filter(searchables, "PetitFixedFishing")
        assertEquals("PetitFixedFishing", (taskHits.first().entry.location as SettingLocation.TaskDetail).taskName)
        val optHits = SettingSearchMatcher.filter(searchables, "Fishing_CastStrategy")
        assertEquals("Fishing_CastStrategy", (optHits.single().entry.location as SettingLocation.TaskOption).optionName)

        // 3) 英文关键词跨语命中中文条目
        val enHits = SettingSearchMatcher.filter(searchables, "Plaza Hub")
        assertEquals("aggregator", (enHits.single().entry.location as SettingLocation.WorkbenchGuide).topicId)

        // 4) 拼音首字母与全拼命中
        val pinyinInitialHits = SettingSearchMatcher.filter(searchables, "dddy")
        assertEquals("PetitFixedFishing", (pinyinInitialHits.single().entry.location as SettingLocation.TaskDetail).taskName)
        val fullPinyinHits = SettingSearchMatcher.filter(searchables, "paogan")
        assertEquals("Fishing_CastStrategy", (fullPinyinHits.single().entry.location as SettingLocation.TaskOption).optionName)
        val errPinyinHits = SettingSearchMatcher.filter(searchables, "gjnj")
        assertEquals("GUARD_TOOL_BROKEN", (errPinyinHits.single().entry.location as SettingLocation.ErrorCodeCard).code)

        // 5) 五大分类聚合顺序稳定且自动过滤空组
        val groups = SettingSearchMatcher.groupByCategory(searchables)
        assertEquals(
            listOf(
                SearchResultCategory.SETTINGS,
                SearchResultCategory.TASKS,
                SearchResultCategory.TASK_OPTIONS,
                SearchResultCategory.ERROR_CODES,
                SearchResultCategory.WORKBENCH_GUIDES,
            ),
            groups.map { it.category },
        )
        val guides = groups.last().items.map { it.entry.location as SettingLocation.WorkbenchGuide }
        assertEquals(listOf(false, true), guides.map { it.isHelpScene })
    }

    @Test
    fun `search index cache hits on same locale and rebuilds on locale switch`() {
        SettingSearchIndexCache.clearForTest()
        val entries = listOf(
            SettingSearchEntry(UiText.Verbatim("A"), dummyLocation, anchor = "a"),
        )
        var builds = 0
        val first = SettingSearchIndexCache.getOrBuild("zh-CN", entries) {
            builds++
            entries.map(::resolveForTest)
        }
        val second = SettingSearchIndexCache.getOrBuild("zh-CN", entries) {
            builds++
            entries.map(::resolveForTest)
        }
        assertSame(first, second)
        assertEquals(1, builds)

        val enBuilt = SettingSearchIndexCache.getOrBuild("en-US", entries) {
            builds++
            entries.map(::resolveForTest)
        }
        assertEquals(2, builds)
        assertEquals(first.size, enBuilt.size)
    }

    @Test
    fun `long option description collapses over 100 chars and preserves decimals when extracting first sentence`() {
        val shortDesc = "开启后使用 v0.4.0 自适应抛竿策略。"
        assertFalse(shouldCollapseOptionDescription(shortDesc))
        assertEquals(shortDesc, extractOptionDescriptionSummary(shortDesc))

        val longZh = "开启后按 0.85 秒长按挥斧并自动拾取掉落木材。当树桩附近存在干扰物体时会自动微调镜头并在连续失败后回退安全重定位策略，建议在白线稳定路段启用此项以获得更高效率，同时开启自动吃食确保长时间巡逻续航不断档并减少回城耗时。"
        assertTrue(longZh.length > OPTION_DESC_COLLAPSE_THRESHOLD)
        assertTrue(shouldCollapseOptionDescription(longZh))
        assertEquals("开启后按 0.85 秒长按挥斧并自动拾取掉落木材。", extractOptionDescriptionSummary(longZh))

        val longEn = "Uses v0.4.0 adaptive cast scaling with 0.85s hold time. Automatically recalibrates cast strength after missed bites and switches back to the safe fallback curve when lighting drops."
        assertTrue(longEn.length > OPTION_DESC_COLLAPSE_THRESHOLD)
        assertEquals("Uses v0.4.0 adaptive cast scaling with 0.85s hold time.", extractOptionDescriptionSummary(longEn))
    }

    @Test
    fun `HelpIndexRepository supports workbenches help scenes hotfix overlay fallback and safe doc urls`() {
        val tempRoot = kotlin.io.path.createTempDirectory("help-index-repo-test").toFile()
        try {
            HelpIndexRepository.clearCacheForTest()
            val bundledFile = File(tempRoot, HelpIndexRepository.RELATIVE_PATH)
            bundledFile.parentFile!!.mkdirs()
            bundledFile.writeText(
                """
                {
                  "schema_version": 1,
                  "version": "0.4.13",
                  "workbenches": [
                    {
                      "id": "aggregator",
                      "docSlug": "manual",
                      "docAnchor": "plaza-hub",
                      "zh": { "title": "多服广场", "summary": "跨服聚合", "steps": ["步骤1"], "pitfalls": ["坑1"] },
                      "en": { "title": "Plaza Hub", "summary": "Cross-server hub", "steps": ["Step 1"], "pitfalls": ["Pitfall 1"] }
                    }
                  ],
                  "help_scenes": [
                    {
                      "id": "quick_start",
                      "docSlug": "setup-backends",
                      "actionType": "OPEN_WIZARD",
                      "zh": { "title": "快速上手", "summary": "三步起跑", "steps": ["选后端"], "tips": ["音量减急停"] },
                      "en": { "title": "Quick Start", "summary": "3 steps", "steps": ["Pick backend"], "tips": ["Volume down stops"] }
                    }
                  ]
                }
                """.trimIndent(),
                Charsets.UTF_8,
            )

            val wb = HelpIndexRepository.findWorkbench(tempRoot, "AGGREGATOR")
            assertNotNull(wb)
            assertEquals("Plaza Hub", wb!!.localized(isEnglish = true).title)
            assertEquals("https://petitmeow.cn/docs/manual/#plaza-hub", wb.officialDocUrl(isEnglish = false))
            assertEquals("https://petitmeow.cn/en/docs/manual/#plaza-hub", wb.officialDocUrl(isEnglish = true))
            assertEquals(1, HelpIndexRepository.listWorkbenches(tempRoot).size)

            val scene = HelpIndexRepository.findHelpScene(tempRoot, "quick_start")
            assertNotNull(scene)
            assertEquals("OPEN_WIZARD", scene!!.actionType)
            assertEquals(1, HelpIndexRepository.listHelpScenes(tempRoot).size)

            // 非法 slug 与 anchor 必须安全消毒，永不拼接路径遍历或非官方域
            assertEquals(
                "https://petitmeow.cn/docs/manual/",
                HelpIndexRepository.buildOfficialDocUrl("../evil?x=1", "bad anchor!", isEnglish = false),
            )

            // 损坏的 hotfix/ 叠加层必须安全回退至内置 help_index.json
            val hotfixFile = File(tempRoot, "hotfix/${HelpIndexRepository.RELATIVE_PATH}")
            hotfixFile.parentFile!!.mkdirs()
            hotfixFile.writeText("{corrupt json", Charsets.UTF_8)
            HelpIndexRepository.clearCacheForTest()
            assertEquals("多服广场", HelpIndexRepository.findWorkbench(tempRoot, "aggregator")?.zh?.title)

            // 合法的 hotfix/ 叠加层优先覆盖内置副本
            hotfixFile.writeText(
                """
                {
                  "schema_version": 1,
                  "version": "0.4.14-hf",
                  "workbenches": [
                    {
                      "id": "aggregator",
                      "docSlug": "manual",
                      "zh": { "title": "多服广场（热更）", "summary": "新版摘要", "steps": ["步骤1"], "pitfalls": [] },
                      "en": { "title": "Plaza Hub (HF)", "summary": "Updated", "steps": ["Step 1"], "pitfalls": [] }
                    }
                  ]
                }
                """.trimIndent(),
                Charsets.UTF_8,
            )
            HelpIndexRepository.clearCacheForTest()
            assertEquals("多服广场（热更）", HelpIndexRepository.findWorkbench(tempRoot, "aggregator")?.zh?.title)
        } finally {
            HelpIndexRepository.clearCacheForTest()
            tempRoot.deleteRecursively()
        }
    }
}
