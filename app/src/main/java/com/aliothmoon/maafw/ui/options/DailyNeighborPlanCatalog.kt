package com.aliothmoon.maafw.ui.options

const val DAILY_NEIGHBOR_PLAN_OPTION = "DailyNeighbor_Plan"
const val DAILY_NEIGHBOR_PLAN_FIELD_NAME = "neighbor_plan"
const val MAX_DAILY_NEIGHBOR_ENTRIES = 24

/**
 * 星湾友邻静态目录项（对应游戏中拥有亲密度/每日闲聊/每日送礼的 12 位友邻）。
 *
 * 头像资源以 128×128 透明 PNG 打包在 `resource/resource/image/neighbors/<slug>.png`，
 * 通过 `MaaPiIcon` 纯离线渲染，零额外联网。
 */
data class DailyNeighborPreset(
    val id: String,
    val name: String,
    val avatarPiPath: String,
    val aliases: List<String> = emptyList(),
)

/** 单个已选友邻的互动卡片配置：左侧展示头像，右侧控制送礼与聊天双开关。 */
data class DailyNeighborPlanEntry(
    val name: String,
    val chat: Boolean = true,
    val gift: Boolean = true,
)

object DailyNeighborPlanCatalog {

    val presets: List<DailyNeighborPreset> = listOf(
        DailyNeighborPreset("yunguo", "云果", "resource/image/neighbors/yunguo.png"),
        DailyNeighborPreset("izuoqi", "伊佐奇", "resource/image/neighbors/izuoqi.png"),
        DailyNeighborPreset("manman", "蛮蛮", "resource/image/neighbors/manman.png"),
        DailyNeighborPreset(
            id = "mianduoli",
            name = "绵朵莉",
            avatarPiPath = "resource/image/neighbors/mianduoli.png",
            aliases = listOf("棉朵莉", "棉朵", "绵朵"),
        ),
        DailyNeighborPreset("huanxue", "幻雪", "resource/image/neighbors/huanxue.png"),
        DailyNeighborPreset(
            id = "rebeier",
            name = "热贝尔",
            avatarPiPath = "resource/image/neighbors/rebeier.png",
            aliases = listOf("热贝儿"),
        ),
        DailyNeighborPreset("duojielang", "多杰朗", "resource/image/neighbors/duojielang.png"),
        DailyNeighborPreset(
            id = "safeili",
            name = "萨飞里",
            avatarPiPath = "resource/image/neighbors/safeili.png",
            aliases = listOf("萨菲里"),
        ),
        DailyNeighborPreset("naleina", "纳蕾娜", "resource/image/neighbors/naleina.png"),
        DailyNeighborPreset("hapeinuo", "哈佩诺", "resource/image/neighbors/hapeinuo.png"),
        DailyNeighborPreset(
            id = "tika",
            name = "缇卡",
            avatarPiPath = "resource/image/neighbors/tika.png",
            aliases = listOf("媞卡"),
        ),
        DailyNeighborPreset("heyu", "鹤玉", "resource/image/neighbors/heyu.png"),
    )

    private val presetByCanonicalName: Map<String, DailyNeighborPreset> =
        presets.associateBy { it.name }

    private val aliasToCanonical: Map<String, String> = buildMap {
        presets.forEach { preset ->
            put(preset.name, preset.name)
            preset.aliases.forEach { alias -> put(alias, preset.name) }
        }
    }

    fun canonicalizeName(raw: String): String {
        val compact = raw.replace("\u3000", "").trim()
        if (compact.isEmpty()) return ""
        return aliasToCanonical[compact] ?: compact
    }

    fun sanitizeCustomName(raw: String): String? {
        val clean = canonicalizeName(raw)
        if (clean.isEmpty() || clean.length > 20) return null
        if (clean.any { it == ',' || it == '，' || it == ':' || it == ';' || it == '\n' || it == '\r' }) {
            return null
        }
        return clean
    }

    fun presetFor(name: String): DailyNeighborPreset? =
        presetByCanonicalName[canonicalizeName(name)]

    fun avatarPiPathFor(name: String): String? = presetFor(name)?.avatarPiPath

    /**
     * 解析紧凑序列化字符串 `云果:1:1,伊佐奇:1:0`（`名称:聊天(0|1):送礼(0|1)`）。
     * 空串表示「未单独点选，默认全员闲聊 + 送礼」。
     */
    fun parse(raw: String): List<DailyNeighborPlanEntry> {
        val trimmed = raw.trim()
        if (trimmed.isEmpty()) return emptyList()
        val result = ArrayList<DailyNeighborPlanEntry>()
        val seen = LinkedHashSet<String>()
        trimmed.split(',', '，', ';', '\n', '\r').forEach { token ->
            val t = token.trim()
            if (t.isEmpty()) return@forEach
            val parts = t.split(':')
            val name = canonicalizeName(parts.firstOrNull().orEmpty())
            if (name.isEmpty() || !seen.add(name)) return@forEach
            val chat = parts.getOrNull(1)?.let { it != "0" && !it.equals("false", ignoreCase = true) } ?: true
            val gift = parts.getOrNull(2)?.let { it != "0" && !it.equals("false", ignoreCase = true) } ?: true
            result.add(DailyNeighborPlanEntry(name = name, chat = chat, gift = gift))
        }
        return result
    }

    fun serialize(entries: List<DailyNeighborPlanEntry>): String {
        if (entries.isEmpty()) return ""
        val seen = LinkedHashSet<String>()
        val out = ArrayList<String>(entries.size)
        entries.forEach { e ->
            val name = canonicalizeName(e.name)
            if (name.isEmpty() || !seen.add(name)) return@forEach
            val c = if (e.chat) "1" else "0"
            val g = if (e.gift) "1" else "0"
            out.add("$name:$c:$g")
        }
        return out.joinToString(",")
    }

    fun toggleNeighbor(
        current: List<DailyNeighborPlanEntry>,
        name: String,
    ): List<DailyNeighborPlanEntry> {
        val canonical = canonicalizeName(name)
        if (canonical.isEmpty()) return current
        val existingIdx = current.indexOfFirst { canonicalizeName(it.name) == canonical }
        return if (existingIdx >= 0) {
            current.toMutableList().apply { removeAt(existingIdx) }
        } else {
            if (current.size >= MAX_DAILY_NEIGHBOR_ENTRIES) current
            else current + DailyNeighborPlanEntry(name = canonical, chat = true, gift = true)
        }
    }

    fun updateFlags(
        current: List<DailyNeighborPlanEntry>,
        name: String,
        chat: Boolean? = null,
        gift: Boolean? = null,
    ): List<DailyNeighborPlanEntry> {
        val canonical = canonicalizeName(name)
        return current.map { entry ->
            if (canonicalizeName(entry.name) == canonical) {
                entry.copy(
                    chat = chat ?: entry.chat,
                    gift = gift ?: entry.gift,
                )
            } else {
                entry
            }
        }
    }

    fun selectAllPresets(): List<DailyNeighborPlanEntry> =
        presets.map { DailyNeighborPlanEntry(name = it.name, chat = true, gift = true) }
}
