package com.aliothmoon.maafw.util

import java.text.Normalizer
import java.util.Locale

/**
 * 全局离线汉字拼音与首字母检索工具（上游 #455，纯 Kotlin 零重依赖）。
 *
 * 设计要点：
 * 1. 内置 `U+4E00..U+9FFF` 全部 20,992 个 CJK 统一表意文字的 9-bit 紧凑拼音索引表，
 *    并补充游戏图鉴生僻鱼类汉字（`U+4C3E` 倒刺䰾 `ba`、`U+9FD5` 玫瑰鿕 `dan`）及 160+ 常见多音字；
 * 2. 自动兼容 `ü` 的 `v`/`u` 双向输入（如 `lvxrk` / `luxrk` 均可命中「绿向日葵」）；
 * 3. 支持全拼、首字母、声母/音节前缀、中拼混输（如 `时yt`）、空格忽略（`shi yu`）及多词组合检索；
 * 4. 使用容量受限的线程安全 LRU 缓存复用预编译的拼音索引，保证千级图鉴列表按键实时过滤耗时 < 1 ms。
 */
object PinyinSearch {
    private const val CJK_START: Int = 0x4E00
    private const val CJK_END: Int = 0x9FFF
    private const val CJK_COUNT: Int = CJK_END - CJK_START + 1
    private const val MAX_CACHE_ENTRIES: Int = 4096

    private val WHITESPACE_REGEX = Regex("\\s+")
    private val DIGIT_REGEX = Regex("\\d")
    private val UPPER_STAR_CODE_REGEX = Regex("^[A-Z]{8}$")
    private val EMPTY_READINGS: Array<String> = emptyArray()

    /**
     * 预编译的单条文本拼音索引。
     * [readings] 与 [lowerText] 逐字符一一对应：非汉字位置为空数组，汉字位置为去声调小写拼音列表（含 `v`/`u` 变体）。
     */
    private class IndexedText(
        val lowerText: String,
        val hasHanzi: Boolean,
        val readings: Array<Array<String>>,
    )

    private val cacheLock = Any()
    private val indexCache = object : LinkedHashMap<String, IndexedText>(256, 0.75f, true) {
        override fun removeEldestEntry(eldest: MutableMap.MutableEntry<String, IndexedText>?): Boolean =
            size > MAX_CACHE_ENTRIES
    }

    /** 懒加载解包 20,992 条 9-bit 索引至 O(1) 短整型数组（首次初始化约 1-2 ms）。 */
    private val primaryTable: ShortArray by lazy(LazyThreadSafetyMode.SYNCHRONIZED) {
        decodePrimaryTable()
    }

    /** 扩展多音字与生僻字符展开表（自动附带 `v`/`u` 变体，纯只读）。 */
    private val expandedOverrides: Map<Int, Array<String>> by lazy(LazyThreadSafetyMode.SYNCHRONIZED) {
        buildMap(POLYPHONE_OVERRIDES.size) {
            for ((cp, rawReadings) in POLYPHONE_OVERRIDES) {
                put(cp, expandUmlautVariants(rawReadings))
            }
        }
    }

    /** 单读音汉字共享的 `Array<String>` 池，避免为 2 万字重复分配小数组。 */
    private val expandedSingleSyllables: Array<Array<String>> by lazy(LazyThreadSafetyMode.SYNCHRONIZED) {
        Array(SYLLABLES.size) { idx ->
            val syl = SYLLABLES[idx]
            if (syl.isEmpty()) EMPTY_READINGS else expandUmlautVariants(arrayOf(syl))
        }
    }

    /**
     * 判断查询串是否为需走本地拼音匹配的拉丁/中拼混合输入（对齐上游 `pinyinSearch.ts`）。
     * 排除纯数字、含数字的编号及 8 位大写星码，确保精确 ID/星码查询不误判为拼音。
     */
    fun isPinyinSearchQuery(query: String): Boolean {
        val normalized = normalizeNfkc(query).trim()
        if (normalized.isEmpty() || DIGIT_REGEX.containsMatchIn(normalized)) return false
        if (UPPER_STAR_CODE_REGEX.matches(normalized)) return false
        var latinCount = 0
        var hasHan = false
        for (ch in normalized) {
            when {
                isAsciiLetter(ch) -> latinCount++
                isHanzi(ch) -> hasHan = true
                ch.isWhitespace() -> Unit
                else -> return false
            }
        }
        if (latinCount == 0) return false
        return latinCount >= 2 || hasHan
    }

    /** 返回单个汉字的全部去声调小写拼音读音（含多音字与 `v`/`u` 变体）；非汉字返回空列表。 */
    fun pinyinOf(ch: Char): List<String> = readingsForChar(ch).asList()

    /** 将文本中的汉字转换为首选读音全拼，非汉字原样保留。 */
    fun fullPinyin(text: String, separator: String = ""): String {
        if (text.isEmpty()) return ""
        val normalized = normalizeNfkc(text)
        val out = StringBuilder(normalized.length * 3)
        var lastWasSyllable = false
        for (ch in normalized) {
            val readings = readingsForChar(ch)
            if (readings.isNotEmpty()) {
                if (separator.isNotEmpty() && lastWasSyllable) out.append(separator)
                out.append(readings[0])
                lastWasSyllable = true
            } else {
                out.append(ch)
                lastWasSyllable = false
            }
        }
        return out.toString()
    }

    /** 提取文本的首字母串（汉字取首选读音首字母，拉丁字母/数字小写保留，跳过空白与分隔符）。 */
    fun initials(text: String): String {
        if (text.isEmpty()) return ""
        val normalized = normalizeNfkc(text)
        val out = StringBuilder(normalized.length)
        for (ch in normalized) {
            val readings = readingsForChar(ch)
            when {
                readings.isNotEmpty() -> out.append(readings[0][0])
                ch.isLetterOrDigit() -> out.append(ch.lowercaseChar())
            }
        }
        return out.toString()
    }

    /**
     * 判断单段文本是否命中查询词：
     * 1. NFKC 归一化、忽略大小写的原文子串包含（覆盖纯中文、英文、数字与符号）；
     * 2. 含拉丁字母且文本含汉字时，执行连续拼音/首字母/音节前缀/中拼混输匹配（忽略查询内空格）。
     */
    fun matches(text: String?, query: String): Boolean {
        if (text == null) return false
        val needle = normalizeNfkc(query).trim().lowercase(Locale.ROOT)
        if (needle.isEmpty()) return true
        return matchesNormalizedNeedle(text, needle)
    }

    /** 判断查询词是否命中候选字段列表中的任意一项；空查询在存在任一非空候选时返回 `true`。 */
    fun matchesAny(query: String, vararg values: String?): Boolean {
        val needle = normalizeNfkc(query).trim().lowercase(Locale.ROOT)
        if (needle.isEmpty()) return values.any { it != null }
        return values.any { it != null && matchesNormalizedNeedle(it, needle) }
    }

    /** [matchesAny] 的集合重载。 */
    fun matchesAny(query: String, values: Iterable<String?>): Boolean {
        val needle = normalizeNfkc(query).trim().lowercase(Locale.ROOT)
        if (needle.isEmpty()) return values.any { it != null }
        return values.any { it != null && matchesNormalizedNeedle(it, needle) }
    }

    /**
     * 支持空格分隔的多词组合匹配（AND 语义）：
     * 优先整体作为连续拼音短语匹配（如 `"shi yu"` 命中「时鱼汤」），
     * 若未整体命中则按空白切分，要求每个子词均命中至少一个候选字段（如 `"lc diban"` 命中「凉草编织地板」）。
     */
    fun matchesAllTokens(query: String, vararg values: String?): Boolean {
        val needle = normalizeNfkc(query).trim().lowercase(Locale.ROOT)
        if (needle.isEmpty()) return values.any { it != null }
        if (values.any { it != null && matchesNormalizedNeedle(it, needle) }) return true
        val tokens = needle.split(WHITESPACE_REGEX).filter { it.isNotEmpty() }
        if (tokens.size <= 1) return false
        return tokens.all { token ->
            values.any { it != null && matchesNormalizedNeedle(it, token) }
        }
    }

    /** 清空内部预编译索引缓存（仅供测试或内存压力释放调用）。 */
    fun clearCache() {
        synchronized(cacheLock) {
            indexCache.clear()
        }
    }

    private fun matchesNormalizedNeedle(text: String, needle: String): Boolean {
        val indexed = getOrBuildIndex(text)
        if (indexed.lowerText.contains(needle)) return true
        if (!indexed.hasHanzi || !containsAsciiLetter(needle)) return false

        val compactNeedle = stripWhitespace(needle)
        if (compactNeedle.isEmpty()) return true
        if (indexed.lowerText.contains(compactNeedle)) return true

        val textLen = indexed.lowerText.length
        val needleLen = compactNeedle.length
        val failed = BooleanArray(textLen * needleLen)
        for (start in 0..<textLen) {
            if (matchFrom(indexed, start, compactNeedle, 0, failed)) {
                return true
            }
        }
        return false
    }

    /**
     * 从文本位置 [textIdx] 起尝试连续匹配 [needle] 从 [needleIdx] 开始的剩余串：
     * - 汉字节点：可按原字面、完整读音、单字母首字母、`zh`/`ch`/`sh` 双字母声母推进到下一字符，
     *   或在耗尽整个 [needle] 时接受任意非空读音前缀（支持 `shiyut` 命中「时鱼汤」）；
     * - 分隔符节点（位于已匹配序列中间）：可被透明跳过，使 `tfcxlhy` 命中「塔法创想礼盒·一」；
     * - 其它字符节点：须字面相等。
     *
     * 通过 [failed] 记忆化已确认失败的 `(textIdx, needleIdx)` 状态，并将中拼跨词前跳收敛为单步递归，
     * 确保最坏时间复杂度严格收敛至 O(N * M)。
     */
    private fun matchFrom(
        indexed: IndexedText,
        textIdx: Int,
        needle: String,
        needleIdx: Int,
        failed: BooleanArray,
    ): Boolean {
        if (needleIdx >= needle.length) return true
        if (textIdx >= indexed.lowerText.length) return false

        val stateKey = textIdx * needle.length + needleIdx
        if (failed[stateKey]) return false

        val ch = indexed.lowerText[textIdx]
        val targetCh = needle[needleIdx]

        // 位于匹配过程中的非字母数字标点/引号/间隔符允许透明跳过（与 initials() 过滤口径一致，
        // 避免遗漏弯引号 “”、波浪号 ~ 等导致「“庆祝开业”沙发」无法命中自身首字母 qzkysf）
        if (needleIdx > 0 && !ch.isLetterOrDigit() && targetCh != ch) {
            if (matchFrom(indexed, textIdx + 1, needle, needleIdx, failed)) return true
        }

        // 原字面精确匹配（支持中拼混输如 `时yt`、英汉混合如 `H84挂画`）
        if (ch == targetCh) {
            if (matchFrom(indexed, textIdx + 1, needle, needleIdx + 1, failed)) return true
        }

        val readings = indexed.readings[textIdx]
        if (readings.isNotEmpty() && isAsciiLetter(targetCh)) {
            val remaining = needle.length - needleIdx
            for (reading in readings) {
                if (reading[0] != targetCh) continue

                // 1. 若剩余查询恰好是该读音的完整前缀，直接结束命中（如 `shiyut` 的末段 `t` 或 `ta`）
                if (remaining <= reading.length && needle.regionMatches(needleIdx, reading, 0, remaining)) {
                    return true
                }

                // 2. 完整音节匹配后继续匹配后续汉字
                if (remaining > reading.length && needle.regionMatches(needleIdx, reading, 0, reading.length)) {
                    if (matchFrom(indexed, textIdx + 1, needle, needleIdx + reading.length, failed)) return true
                }

                // 3. 双字母声母（zh / ch / sh）匹配后继续匹配后续汉字（如 `shyt` -> 时鱼汤）
                if (reading.length >= 2 && reading[1] == 'h' &&
                    (reading[0] == 'z' || reading[0] == 'c' || reading[0] == 's') &&
                    remaining > 2 &&
                    needle[needleIdx + 1] == 'h'
                ) {
                    if (matchFrom(indexed, textIdx + 1, needle, needleIdx + 2, failed)) return true
                }

                // 4. 单字母首字母匹配后继续匹配后续汉字（如 `syt` -> 时鱼汤）
                if (remaining > 1) {
                    if (matchFrom(indexed, textIdx + 1, needle, needleIdx + 1, failed)) return true
                }
            }
        }

        // 中拼混输（如「凉草db」匹配「凉草编织地板」）在汉字与拉丁字母边界处允许按序跨词前跳，
        // 纯拉丁查询仍保持严格连续以控制大词表检索噪声；此处仅推进 1 格并由同一 needleIdx 递推，
        // 与记忆化表配合把整段前跳摊还至 O(1)/状态。
        if (needleIdx > 0) {
            val prevTarget = needle[needleIdx - 1]
            val isScriptBoundary = (isHanzi(prevTarget) && isAsciiLetter(targetCh)) ||
                (isAsciiLetter(prevTarget) && isHanzi(targetCh))
            if (isScriptBoundary) {
                if (matchFrom(indexed, textIdx + 1, needle, needleIdx, failed)) return true
            }
        }

        failed[stateKey] = true
        return false
    }

    private fun getOrBuildIndex(text: String): IndexedText {
        synchronized(cacheLock) {
            indexCache[text]?.let { return it }
        }
        val normalized = normalizeNfkc(text)
        val lower = normalized.lowercase(Locale.ROOT)
        var hasHan = false
        val readings = Array(lower.length) { idx ->
            val r = readingsForChar(lower[idx])
            if (r.isNotEmpty()) hasHan = true
            r
        }
        val built = IndexedText(lowerText = lower, hasHanzi = hasHan, readings = readings)
        synchronized(cacheLock) {
            indexCache[text] = built
        }
        return built
    }

    private fun readingsForChar(ch: Char): Array<String> {
        val cp = ch.code
        expandedOverrides[cp]?.let { return it }
        if (cp in CJK_START..CJK_END) {
            val sylId = primaryTable[cp - CJK_START].toInt() and 0x1FF
            if (sylId in 1..<SYLLABLES.size) {
                return expandedSingleSyllables[sylId]
            }
        }
        return EMPTY_READINGS
    }

    private fun expandUmlautVariants(raw: Array<String>): Array<String> {
        val out = LinkedHashSet<String>(raw.size + 2)
        for (syl in raw) {
            out.add(syl)
            when (syl) {
                "lv" -> out.add("lu")
                "nv" -> out.add("nu")
                "lue" -> out.add("lve")
                "lve" -> out.add("lue")
                "nue" -> out.add("nve")
                "nve" -> out.add("nue")
            }
        }
        return out.toTypedArray()
    }

    private fun decodePrimaryTable(): ShortArray {
        val joined = StringBuilder(32000).apply {
            for (chunk in PRIMARY_TABLE_BASE64_CHUNKS) append(chunk)
        }.toString()
        val packed = decodeAsciiBase64(joined)
        val table = ShortArray(CJK_COUNT)
        var bitBuf = 0
        var bitLen = 0
        var byteIdx = 0
        for (i in 0..<CJK_COUNT) {
            while (bitLen < 9 && byteIdx < packed.size) {
                bitBuf = (bitBuf shl 8) or (packed[byteIdx++].toInt() and 0xFF)
                bitLen += 8
            }
            bitLen -= 9
            table[i] = ((bitBuf ushr bitLen) and 0x1FF).toShort()
        }
        return table
    }

    /** 纯 Kotlin 标准 Base64 解码，避免受 Android minSdk 限制（无需 java.util.Base64 或 android.util.Base64）。 */
    private fun decodeAsciiBase64(input: String): ByteArray {
        val len = input.length
        if (len == 0) return ByteArray(0)
        val pad = when {
            len >= 2 && input[len - 1] == '=' && input[len - 2] == '=' -> 2
            input[len - 1] == '=' -> 1
            else -> 0
        }
        val out = ByteArray((len / 4) * 3 - pad)
        var outIdx = 0
        var i = 0
        while (i + 3 < len) {
            val v0 = base64Value(input[i])
            val v1 = base64Value(input[i + 1])
            val v2 = base64Value(input[i + 2])
            val v3 = base64Value(input[i + 3])
            val triple = (v0 shl 18) or (v1 shl 12) or (v2 shl 6) or v3
            if (outIdx < out.size) out[outIdx++] = (triple ushr 16).toByte()
            if (outIdx < out.size) out[outIdx++] = (triple ushr 8).toByte()
            if (outIdx < out.size) out[outIdx++] = triple.toByte()
            i += 4
        }
        return out
    }

    private fun base64Value(ch: Char): Int = when (ch) {
        in 'A'..'Z' -> ch.code - 'A'.code
        in 'a'..'z' -> ch.code - 'a'.code + 26
        in '0'..'9' -> ch.code - '0'.code + 52
        '+' -> 62
        '/' -> 63
        else -> 0
    }

    private fun normalizeNfkc(value: String): String =
        if (Normalizer.isNormalized(value, Normalizer.Form.NFKC)) value
        else Normalizer.normalize(value, Normalizer.Form.NFKC)

    private fun stripWhitespace(value: String): String {
        var hasWs = false
        for (ch in value) {
            if (ch.isWhitespace()) {
                hasWs = true
                break
            }
        }
        if (!hasWs) return value
        val sb = StringBuilder(value.length)
        for (ch in value) {
            if (!ch.isWhitespace()) sb.append(ch)
        }
        return sb.toString()
    }

    private fun containsAsciiLetter(value: String): Boolean {
        for (ch in value) {
            if (isAsciiLetter(ch)) return true
        }
        return false
    }

    private fun isAsciiLetter(ch: Char): Boolean = (ch in 'a'..'z') || (ch in 'A'..'Z')

    private fun isHanzi(ch: Char): Boolean {
        val cp = ch.code
        return cp in 0x3400..0x9FFF || cp in 0xF900..0xFAFF
    }

    private val SYLLABLES: Array<String> = arrayOf(
        "", "a", "ai", "an", "ang", "ao", "ba", "bai", "ban", "bang", "bao", "bei", "ben", "beng", "bi", "bian",
        "biao", "bie", "bin", "bing", "bo", "bu", "ca", "cai", "can", "cang", "cao", "ce", "cen", "ceng", "cha", "chai",
        "chan", "chang", "chao", "che", "chen", "cheng", "chi", "chong", "chou", "chu", "chua", "chuai", "chuan", "chuang", "chui", "chun",
        "chuo", "ci", "cong", "cou", "cu", "cuan", "cui", "cun", "cuo", "da", "dai", "dan", "dang", "dao", "de", "den",
        "deng", "di", "dia", "dian", "diao", "die", "ding", "diu", "dong", "dou", "du", "duan", "dui", "dun", "duo", "e",
        "ei", "en", "eng", "er", "fa", "fan", "fang", "fei", "fen", "feng", "fiao", "fo", "fou", "fu", "ga", "gai",
        "gan", "gang", "gao", "ge", "gei", "gen", "geng", "gong", "gou", "gu", "gua", "guai", "guan", "guang", "gui", "gun",
        "guo", "ha", "hai", "han", "hang", "hao", "he", "hei", "hen", "heng", "hong", "hou", "hu", "hua", "huai", "huan",
        "huang", "hui", "hun", "huo", "ji", "jia", "jian", "jiang", "jiao", "jie", "jin", "jing", "jiong", "jiu", "ju", "juan",
        "jue", "jun", "ka", "kai", "kan", "kang", "kao", "ke", "kei", "ken", "keng", "kong", "kou", "ku", "kua", "kuai",
        "kuan", "kuang", "kui", "kun", "kuo", "la", "lai", "lan", "lang", "lao", "le", "lei", "leng", "li", "lia", "lian",
        "liang", "liao", "lie", "lin", "ling", "liu", "lo", "long", "lou", "lu", "luan", "lue", "lun", "luo", "lv", "m",
        "ma", "mai", "man", "mang", "mao", "me", "mei", "men", "meng", "mi", "mian", "miao", "mie", "min", "ming", "miu",
        "mo", "mou", "mu", "n", "na", "nai", "nan", "nang", "nao", "ne", "nei", "nen", "neng", "ni", "nian", "niang",
        "niao", "nie", "nin", "ning", "niu", "nong", "nou", "nu", "nuan", "nue", "nun", "nuo", "nv", "o", "ou", "pa",
        "pai", "pan", "pang", "pao", "pei", "pen", "peng", "pi", "pian", "piao", "pie", "pin", "ping", "po", "pou", "pu",
        "qi", "qia", "qian", "qiang", "qiao", "qie", "qin", "qing", "qiong", "qiu", "qu", "quan", "que", "qun", "ran", "rang",
        "rao", "re", "ren", "reng", "ri", "rong", "rou", "ru", "ruan", "rui", "run", "ruo", "sa", "sai", "san", "sang",
        "sao", "se", "sen", "seng", "sha", "shai", "shan", "shang", "shao", "she", "shei", "shen", "sheng", "shi", "shou", "shu",
        "shua", "shuai", "shuan", "shuang", "shui", "shun", "shuo", "si", "song", "sou", "su", "suan", "sui", "sun", "suo", "ta",
        "tai", "tan", "tang", "tao", "te", "teng", "ti", "tian", "tiao", "tie", "ting", "tong", "tou", "tu", "tuan", "tui",
        "tun", "tuo", "wa", "wai", "wan", "wang", "wei", "wen", "weng", "wo", "wu", "xi", "xia", "xian", "xiang", "xiao",
        "xie", "xin", "xing", "xiong", "xiu", "xu", "xuan", "xue", "xun", "ya", "yan", "yang", "yao", "ye", "yi", "yin",
        "ying", "yo", "yong", "you", "yu", "yuan", "yue", "yun", "za", "zai", "zan", "zang", "zao", "ze", "zei", "zen",
        "zeng", "zha", "zhai", "zhan", "zhang", "zhao", "zhe", "zhen", "zheng", "zhi", "zhong", "zhou", "zhu", "zhua", "zhuai", "zhuan",
        "zhuang", "zhui", "zhun", "zhuo", "zi", "zong", "zou", "zu", "zuan", "zui", "zun", "zuo",
    )

    private val POLYPHONE_OVERRIDES: Map<Int, Array<String>> = mapOf(
        0x4C3E to arrayOf("ba"),
        0x4E01 to arrayOf("ding", "zheng"),
        0x4E50 to arrayOf("le", "yue"),
        0x4E58 to arrayOf("cheng", "sheng"),
        0x4E86 to arrayOf("le", "liao"),
        0x4EC0 to arrayOf("shen", "shi"),
        0x4EC7 to arrayOf("chou", "qiu"),
        0x4ED4 to arrayOf("zai", "zi"),
        0x4F1A to arrayOf("hui", "kuai"),
        0x4F20 to arrayOf("chuan", "zhuan"),
        0x4F2F to arrayOf("bo", "bai"),
        0x4F3C to arrayOf("si", "shi"),
        0x4F5B to arrayOf("fo", "fu"),
        0x4FBF to arrayOf("bian", "pian"),
        0x50B3 to arrayOf("chuan", "zhuan"),
        0x51AF to arrayOf("feng", "ping"),
        0x51C9 to arrayOf("liang"),
        0x5228 to arrayOf("bao", "pao"),
        0x524A to arrayOf("xiao", "xue"),
        0x525D to arrayOf("bo", "bao"),
        0x5265 to arrayOf("bo", "bao"),
        0x52B2 to arrayOf("jin", "jing"),
        0x52C1 to arrayOf("jin", "jing"),
        0x52D2 to arrayOf("le", "lei"),
        0x5319 to arrayOf("chi", "shi"),
        0x533A to arrayOf("qu", "ou"),
        0x5340 to arrayOf("qu", "ou"),
        0x5355 to arrayOf("dan", "shan", "chan"),
        0x535C to arrayOf("bo", "bu"),
        0x5361 to arrayOf("ka", "qia"),
        0x53A6 to arrayOf("sha", "xia"),
        0x53C2 to arrayOf("can", "shen", "cen"),
        0x53C3 to arrayOf("can", "shen", "cen"),
        0x53E5 to arrayOf("ju", "gou"),
        0x53F6 to arrayOf("ye", "xie"),
        0x5408 to arrayOf("he", "ge"),
        0x5458 to arrayOf("yuan", "yun"),
        0x548C to arrayOf("he", "huo", "hu"),
        0x5496 to arrayOf("ka", "ga"),
        0x54AF to arrayOf("ge", "lo"),
        0x54B3 to arrayOf("ke", "hai"),
        0x54BD to arrayOf("yan", "ye"),
        0x54E1 to arrayOf("yuan", "yun"),
        0x54EA to arrayOf("na", "nei", "ne"),
        0x5594 to arrayOf("wo", "o"),
        0x55AE to arrayOf("dan", "shan", "chan"),
        0x5708 to arrayOf("quan", "juan"),
        0x5730 to arrayOf("di", "de"),
        0x57CB to arrayOf("mai", "man"),
        0x585E to arrayOf("sai", "se"),
        0x58F3 to arrayOf("ke", "qiao"),
        0x5927 to arrayOf("da", "dai"),
        0x5939 to arrayOf("jia", "ga"),
        0x593E to arrayOf("jia", "ga"),
        0x5947 to arrayOf("qi", "ji"),
        0x5BBF to arrayOf("su", "xiu"),
        0x5C3A to arrayOf("chi", "che"),
        0x5C3E to arrayOf("wei", "yi"),
        0x5C4F to arrayOf("ping", "bing"),
        0x5DEE to arrayOf("cha", "chai", "ci"),
        0x5DF7 to arrayOf("xiang", "hang"),
        0x5E72 to arrayOf("gan"),
        0x5EA6 to arrayOf("du", "duo"),
        0x5EC8 to arrayOf("sha", "xia"),
        0x5F04 to arrayOf("nong", "long"),
        0x5F37 to arrayOf("qiang", "jiang"),
        0x5F39 to arrayOf("dan", "tan"),
        0x5F3A to arrayOf("qiang", "jiang"),
        0x5F48 to arrayOf("dan", "tan"),
        0x5F97 to arrayOf("de", "dei"),
        0x5FD2 to arrayOf("te", "tei"),
        0x6076 to arrayOf("e", "wu"),
        0x60E1 to arrayOf("e", "wu"),
        0x6241 to arrayOf("bian", "pian"),
        0x624E to arrayOf("zha", "za"),
        0x6252 to arrayOf("ba", "pa"),
        0x6298 to arrayOf("zhe", "she"),
        0x62B9 to arrayOf("mo", "ma"),
        0x62E9 to arrayOf("ze", "zhai"),
        0x63D0 to arrayOf("ti", "di"),
        0x64C7 to arrayOf("ze", "zhai"),
        0x6512 to arrayOf("zan", "cuan"),
        0x6570 to arrayOf("shu", "shuo"),
        0x6578 to arrayOf("shu", "shuo"),
        0x66B4 to arrayOf("bao", "pu"),
        0x66FE to arrayOf("ceng", "zeng"),
        0x6703 to arrayOf("hui", "kuai"),
        0x671D to arrayOf("chao", "zhao"),
        0x672F to arrayOf("shu", "zhu"),
        0x6734 to arrayOf("pu", "piao"),
        0x6749 to arrayOf("shan", "sha"),
        0x67CF to arrayOf("bai", "bo"),
        0x67E5 to arrayOf("cha", "zha"),
        0x67F5 to arrayOf("zha", "shan"),
        0x6805 to arrayOf("zha", "shan"),
        0x6816 to arrayOf("qi", "xi"),
        0x6821 to arrayOf("xiao", "jiao"),
        0x68F2 to arrayOf("qi", "xi"),
        0x69DB to arrayOf("kan", "jian"),
        0x6A02 to arrayOf("le", "yue"),
        0x6A21 to arrayOf("mo", "mu"),
        0x6ABB to arrayOf("kan", "jian"),
        0x6BB7 to arrayOf("yin", "yan"),
        0x6BBC to arrayOf("ke", "qiao"),
        0x6C64 to arrayOf("tang", "shang"),
        0x6CA1 to arrayOf("mei", "mo"),
        0x6CCA to arrayOf("bo", "po"),
        0x6E6F to arrayOf("tang", "shang"),
        0x6F84 to arrayOf("cheng", "deng"),
        0x7011 to arrayOf("pu", "bao"),
        0x70AE to arrayOf("pao", "bao"),
        0x70D9 to arrayOf("lao", "luo"),
        0x719F to arrayOf("shu", "shou"),
        0x722A to arrayOf("zhua", "zhao"),
        0x7387 to arrayOf("lv", "shuai"),
        0x755C to arrayOf("chu", "xu"),
        0x756A to arrayOf("fan", "pan"),
        0x7684 to arrayOf("de", "di"),
        0x76D6 to arrayOf("gai", "ge"),
        0x76DB to arrayOf("sheng", "cheng"),
        0x7701 to arrayOf("sheng", "xing"),
        0x7740 to arrayOf("zhe", "zhao", "zhuo"),
        0x77F3 to arrayOf("shi", "dan"),
        0x7985 to arrayOf("chan", "shan"),
        0x79D8 to arrayOf("mi", "bi"),
        0x79F0 to arrayOf("cheng", "chen"),
        0x7A31 to arrayOf("cheng", "chen"),
        0x7C98 to arrayOf("zhan", "nian"),
        0x7CFB to arrayOf("xi", "ji"),
        0x7D04 to arrayOf("yue", "yao"),
        0x7D05 to arrayOf("hong", "gong"),
        0x7D66 to arrayOf("gei", "ji"),
        0x7DA0 to arrayOf("lv", "lu"),
        0x7E41 to arrayOf("fan", "po"),
        0x7E6B to arrayOf("xi", "ji"),
        0x7E96 to arrayOf("xian", "qian"),
        0x7EA2 to arrayOf("hong", "gong"),
        0x7EA4 to arrayOf("xian", "qian"),
        0x7EA6 to arrayOf("yue", "yao"),
        0x7ED9 to arrayOf("gei", "ji"),
        0x7EFF to arrayOf("lv", "lu"),
        0x7F2A to arrayOf("miao", "miu"),
        0x80CC to arrayOf("bei"),
        0x80D6 to arrayOf("pang", "pan"),
        0x814C to arrayOf("yan", "a"),
        0x81C2 to arrayOf("bi", "bei"),
        0x81ED to arrayOf("chou", "xiu"),
        0x8272 to arrayOf("se", "shai"),
        0x827E to arrayOf("ai", "yi"),
        0x8304 to arrayOf("qie", "jia"),
        0x831C to arrayOf("qian", "xi"),
        0x8377 to arrayOf("he"),
        0x843D to arrayOf("luo", "la", "lao"),
        0x8449 to arrayOf("ye", "xie"),
        0x84CB to arrayOf("gai", "ge"),
        0x84DD to arrayOf("lan"),
        0x8513 to arrayOf("man", "wan"),
        0x851A to arrayOf("wei", "yu"),
        0x8584 to arrayOf("bao", "bo"),
        0x85CF to arrayOf("cang", "zang"),
        0x868C to arrayOf("bang", "beng"),
        0x86E4 to arrayOf("ge", "ha"),
        0x8840 to arrayOf("xue", "xie"),
        0x884C to arrayOf("xing", "hang"),
        0x8853 to arrayOf("shu", "zhu"),
        0x88C1 to arrayOf("cai"),
        0x88F3 to arrayOf("shang", "chang"),
        0x898B to arrayOf("jian", "xian"),
        0x89BA to arrayOf("jue", "jiao"),
        0x89C1 to arrayOf("jian", "xian"),
        0x89C9 to arrayOf("jue", "jiao"),
        0x89D2 to arrayOf("jiao", "jue"),
        0x89E3 to arrayOf("jie", "xie"),
        0x8AAA to arrayOf("shuo", "shui"),
        0x8AB0 to arrayOf("shui", "shei"),
        0x8ABF to arrayOf("tiao", "diao"),
        0x8BF4 to arrayOf("shuo", "shui"),
        0x8C01 to arrayOf("shui", "shei"),
        0x8C03 to arrayOf("tiao", "diao"),
        0x8C37 to arrayOf("gu", "yu"),
        0x8D3E to arrayOf("jia", "gu"),
        0x8ECA to arrayOf("che", "ju"),
        0x8F66 to arrayOf("che", "ju"),
        0x8FD8 to arrayOf("hai", "huan"),
        0x8FD9 to arrayOf("zhe", "zhei"),
        0x9019 to arrayOf("zhe", "zhei"),
        0x9084 to arrayOf("hai", "huan"),
        0x90FD to arrayOf("dou", "du"),
        0x9183 to arrayOf("yan", "a"),
        0x91C7 to arrayOf("cai"),
        0x91CD to arrayOf("zhong", "chong"),
        0x9470 to arrayOf("yao", "yue"),
        0x94A5 to arrayOf("yao", "yue"),
        0x94DB to arrayOf("dang", "cheng"),
        0x9577 to arrayOf("chang", "zhang"),
        0x957F to arrayOf("chang", "zhang"),
        0x963F to arrayOf("a", "e"),
        0x964D to arrayOf("jiang", "xiang"),
        0x96C0 to arrayOf("que", "qiao"),
        0x9732 to arrayOf("lu", "lou"),
        0x9888 to arrayOf("jing", "geng"),
        0x98A4 to arrayOf("chan", "zhan"),
        0x9F9C to arrayOf("gui", "jun", "qiu"),
        0x9F9F to arrayOf("gui", "jun", "qiu"),
        0x9FD5 to arrayOf("dan"),
    )

    /**
     * `U+4E00..U+9FFF` 20,992 个汉字的 9-bit 紧凑拼音索引（索引值对应 [SYLLABLES]，0 表示未收录）。
     * 分段数组存放，避免超长 `+` 字符串拼接树拖慢 kotlinc 编译。
     */
    private val PRIMARY_TABLE_BASE64_CHUNKS: Array<String> = arrayOf(
        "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",
    )
}
