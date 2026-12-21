package com.aliothmoon.maafw.log

import io.github.huanxin886.petitmeow.core.logging.ObservabilityRedactor
import java.io.BufferedInputStream
import java.io.ByteArrayOutputStream
import java.io.File
import java.io.FileInputStream
import java.io.IOException
import java.util.Locale
import java.util.zip.CRC32
import java.util.zip.GZIPInputStream
import java.util.zip.ZipEntry
import java.util.zip.ZipOutputStream

/**
 * Bounded helpers for MaaFramework v6 `.log.gz` rotated backups:
 * - Strictly caps decompressed bytes and tail window to prevent OOM / gzip-bomb stalls.
 * - Stores already-compressed `.log.gz` with `ZipEntry.STORED` when no redaction is needed,
 *   avoiding redundant double compression.
 * - Decompresses and redacts line-by-line with a hard byte ceiling when secret redaction is active.
 */
internal object GzipLogSupport {

    const val DEFAULT_MAX_DECOMPRESSED_BYTES: Long = 4L * 1024 * 1024
    const val DEFAULT_MAX_EXPORT_DECOMPRESSED_BYTES: Long = 16L * 1024 * 1024
    const val DEFAULT_MAX_TAIL_LINES: Int = 2000
    private const val STREAM_BUFFER_SIZE: Int = 8 * 1024

    data class BoundedTailResult(
        val text: String,
        val rawBytes: Long,
        val truncated: Boolean,
    )

    fun isGzippedLog(file: File): Boolean =
        file.name.lowercase(Locale.US).endsWith(".log.gz")

    /**
     * Reads the tail of a `.log.gz` file while bounding both retained memory ([maxTailBytes])
     * and total decompressed stream bytes ([maxDecompressedBytes]).
     *
     * Throws [IOException] on corrupt or truncated gzip streams so callers can degrade gracefully.
     */
    fun readBoundedTail(
        file: File,
        maxTailBytes: Int,
        maxDecompressedBytes: Long = DEFAULT_MAX_DECOMPRESSED_BYTES,
        maxLines: Int = DEFAULT_MAX_TAIL_LINES,
    ): BoundedTailResult {
        val tailCap = maxTailBytes.coerceAtLeast(1)
        val totalCap = maxDecompressedBytes.coerceAtLeast(tailCap.toLong())
        val lineCap = maxLines.coerceAtLeast(1)

        val ring = ByteArray(tailCap)
        var ringPos = 0
        var ringCount = 0
        var totalRead = 0L
        var hitDecompressCap = false

        GZIPInputStream(BufferedInputStream(FileInputStream(file), STREAM_BUFFER_SIZE)).use { gz ->
            val chunk = ByteArray(STREAM_BUFFER_SIZE)
            while (true) {
                val remainingAllowed = totalCap - totalRead
                if (remainingAllowed <= 0L) {
                    // Probe 1 byte to check whether more compressed payload exists beyond the ceiling.
                    if (gz.read() >= 0) {
                        hitDecompressCap = true
                    }
                    break
                }
                val toRead = minOf(chunk.size.toLong(), remainingAllowed).toInt()
                val n = gz.read(chunk, 0, toRead)
                if (n < 0) break
                if (n == 0) continue
                totalRead += n
                var offset = 0
                while (offset < n) {
                    val step = minOf(n - offset, tailCap - ringPos)
                    System.arraycopy(chunk, offset, ring, ringPos, step)
                    ringPos = (ringPos + step) % tailCap
                    ringCount = minOf(tailCap, ringCount + step)
                    offset += step
                }
            }
        }

        if (ringCount == 0) {
            return BoundedTailResult(text = "", rawBytes = 0L, truncated = hitDecompressCap)
        }

        val ordered = ByteArray(ringCount)
        val droppedPrefixBytes = totalRead > tailCap
        if (ringCount < tailCap) {
            System.arraycopy(ring, 0, ordered, 0, ringCount)
        } else {
            val firstPart = tailCap - ringPos
            System.arraycopy(ring, ringPos, ordered, 0, firstPart)
            System.arraycopy(ring, 0, ordered, firstPart, ringPos)
        }

        val decoded = String(ordered, Charsets.UTF_8).trim('\u0000')
        val rawLines = decoded.lines()
        val alignedLines = if (droppedPrefixBytes && rawLines.size > 1) {
            rawLines.drop(1)
        } else {
            rawLines
        }
        val hitLineCap = alignedLines.size > lineCap
        val finalLines = if (hitLineCap) alignedLines.takeLast(lineCap) else alignedLines
        val finalText = finalLines.joinToString("\n")
        return BoundedTailResult(
            text = finalText,
            rawBytes = ordered.size.toLong(),
            truncated = hitDecompressCap || droppedPrefixBytes || hitLineCap,
        )
    }

    /**
     * Copies a `.log.gz` file into [out] using `ZipEntry.STORED` to avoid redundant deflation.
     */
    fun copyStoredGzipEntry(file: File, entryName: String, out: ZipOutputStream) {
        val crc = CRC32()
        var size = 0L
        val buffer = ByteArray(STREAM_BUFFER_SIZE)
        FileInputStream(file).use { input ->
            while (true) {
                val n = input.read(buffer)
                if (n < 0) break
                crc.update(buffer, 0, n)
                size += n
            }
        }
        val entry = ZipEntry(entryName).apply {
            method = ZipEntry.STORED
            time = file.lastModified()
            this.size = size
            compressedSize = size
            this.crc = crc.value
        }
        out.putNextEntry(entry)
        FileInputStream(file).use { input ->
            var remaining = size
            while (remaining > 0L) {
                val n = input.read(buffer, 0, minOf(buffer.size.toLong(), remaining).toInt())
                if (n < 0) break
                out.write(buffer, 0, n)
                remaining -= n
            }
            if (remaining != 0L) {
                throw IOException("File truncated during STORED copy: ${file.name}")
            }
        }
        out.closeEntry()
    }

    /**
     * Decompresses a `.log.gz` file up to [maxDecompressedBytes], redacts secrets line-by-line,
     * and writes plain UTF-8 text into the currently open [ZipOutputStream] entry.
     *
     * Opens GZIPInputStream first so corrupt headers fail before putNextEntry is called.
     */
    fun writeRedactedGzipEntry(
        file: File,
        entryName: String,
        out: ZipOutputStream,
        secrets: List<String>,
        maxDecompressedBytes: Long = DEFAULT_MAX_EXPORT_DECOMPRESSED_BYTES,
    ) {
        val cap = maxDecompressedBytes.coerceAtLeast(1024L)
        GZIPInputStream(BufferedInputStream(FileInputStream(file), STREAM_BUFFER_SIZE)).use { gz ->
            val entry = ZipEntry(entryName).apply { time = file.lastModified() }
            out.putNextEntry(entry)
            val writer = out.bufferedWriter(Charsets.UTF_8)
            val lineBuf = ByteArrayOutputStream(256)
            val chunk = ByteArray(STREAM_BUFFER_SIZE)
            var totalRead = 0L
            var truncated = false

            fun flushLine() {
                val line = lineBuf.toString(Charsets.UTF_8.name()).trimEnd('\r')
                lineBuf.reset()
                val secretMasked = SecretRedaction.redact(line, secrets)
                writer.write(ObservabilityRedactor.redactText(secretMasked, secrets))
                writer.write("\n")
            }

            while (true) {
                val remaining = cap - totalRead
                if (remaining <= 0L) {
                    if (gz.read() >= 0) truncated = true
                    break
                }
                val n = gz.read(chunk, 0, minOf(chunk.size.toLong(), remaining).toInt())
                if (n < 0) break
                totalRead += n
                for (i in 0 until n) {
                    val b = chunk[i].toInt() and 0xFF
                    if (b == '\n'.code) {
                        flushLine()
                    } else {
                        lineBuf.write(b)
                    }
                }
            }
            if (lineBuf.size() > 0) {
                flushLine()
            }
            if (truncated) {
                writer.write("... [truncated gzip log export] ...\n")
            }
            writer.flush()
            out.closeEntry()
        }
    }
}
