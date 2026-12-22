package io.github.huanxin886.petitmeow.core.crypto

import java.io.File
import java.io.InputStream
import java.nio.charset.StandardCharsets
import java.security.MessageDigest
import java.util.Locale

private const val LOWER_HEX = "0123456789abcdef"
private const val STREAM_BUF_BYTES = 64 * 1024
private const val SHA256_HEX_LEN = 64
private val SHA256_PREFIX_REGEX = Regex("""^sha256:""", RegexOption.IGNORE_CASE)
private val SHA256_HEX_REGEX = Regex("""^[0-9a-f]{64}$""")

/** 将字节数组编码为小写 ASCII 十六进制字符串，支持按 [maxHexChars] 截断前若干位。 */
fun ByteArray.toLowerHex(maxHexChars: Int = size * 2): String {
    require(maxHexChars >= 0) { "maxHexChars must be non-negative: $maxHexChars" }
    val targetLen = maxHexChars.coerceAtMost(size * 2)
    val out = CharArray(targetLen)
    var pos = 0
    for (b in this) {
        if (pos >= targetLen) break
        val v = b.toInt() and 0xFF
        out[pos++] = LOWER_HEX[v ushr 4]
        if (pos < targetLen) out[pos++] = LOWER_HEX[v and 0x0F]
    }
    return String(out)
}

fun sha256Hex(bytes: ByteArray): String =
    MessageDigest.getInstance("SHA-256").digest(bytes).toLowerHex()

fun sha256Hex(text: String): String =
    sha256Hex(text.toByteArray(StandardCharsets.UTF_8))

fun sha256Hex(file: File, bufferSize: Int = STREAM_BUF_BYTES): String =
    file.inputStream().use { sha256WithSize(it, bufferSize).second }

/** 流式计算输入流的字节数与完整 64 位小写 SHA-256 摘要。 */
fun sha256WithSize(input: InputStream, bufferSize: Int = STREAM_BUF_BYTES): Pair<Long, String> {
    require(bufferSize > 0) { "bufferSize must be positive: $bufferSize" }
    val digest = MessageDigest.getInstance("SHA-256")
    val buffer = ByteArray(bufferSize)
    var total = 0L
    while (true) {
        val read = input.read(buffer)
        if (read <= 0) break
        digest.update(buffer, 0, read)
        total += read
    }
    return total to digest.digest().toLowerHex()
}

fun sha256ShortHex(text: String, hexLength: Int = 16): String =
    sha256ShortHex(text.toByteArray(StandardCharsets.UTF_8), hexLength)

fun sha256ShortHex(bytes: ByteArray, hexLength: Int = 16): String {
    require(hexLength in 1..SHA256_HEX_LEN) { "hexLength must be in 1..$SHA256_HEX_LEN, got $hexLength" }
    return MessageDigest.getInstance("SHA-256").digest(bytes).toLowerHex(hexLength)
}

/** 规范化 `sha256:<64-hex>` 或裸 64 位十六进制摘要为小写；格式非法或空白返回 `null`。 */
fun normalizeSha256Hex(raw: String?): String? {
    val trimmed = raw?.trim().orEmpty()
    if (trimmed.isEmpty()) return null
    val hex = trimmed.replaceFirst(SHA256_PREFIX_REGEX, "").lowercase(Locale.US)
    return hex.takeIf(SHA256_HEX_REGEX::matches)
}
