package io.github.huanxin886.petitmeow.core.ipc

import io.github.huanxin886.petitmeow.core.logging.LogEvent
import java.nio.ByteBuffer
import java.nio.ByteOrder
import java.nio.charset.StandardCharsets
import java.util.zip.CRC32
import kotlinx.serialization.json.Json

/**
 * Fixed-capacity binary ring buffer over a direct or `ashmem` (`SharedMemory`) `ByteBuffer`.
 * Allows the isolated privileged / MaaAgent runtime to push structured telemetry without cross-UID SQLite access.
 */
class SharedRingBufferChannel private constructor(
    private val buffer: ByteBuffer,
    initializeHeader: Boolean,
) {
    private val codec = Json {
        encodeDefaults = true
        ignoreUnknownKeys = false
        explicitNulls = false
    }

    private val dataCapacity: Int

    init {
        buffer.order(ByteOrder.LITTLE_ENDIAN)
        require(buffer.capacity() >= HEADER_BYTES + MIN_PAYLOAD_BYTES) {
            "Ring buffer requires at least ${HEADER_BYTES + MIN_PAYLOAD_BYTES} bytes, got ${buffer.capacity()}"
        }
        dataCapacity = buffer.capacity() - HEADER_BYTES
        if (initializeHeader) {
            buffer.putInt(OFFSET_MAGIC, MAGIC_PMRB)
            buffer.putInt(OFFSET_CAPACITY, dataCapacity)
            buffer.putInt(OFFSET_WRITE_POS, 0)
            buffer.putInt(OFFSET_READ_POS, 0)
            buffer.putLong(OFFSET_DROPPED_COUNT, 0L)
        } else {
            val magic = buffer.getInt(OFFSET_MAGIC)
            val recordedCap = buffer.getInt(OFFSET_CAPACITY)
            require(magic == MAGIC_PMRB && recordedCap == dataCapacity) {
                "Invalid SharedRingBuffer header (magic=0x${magic.toString(16)}, cap=$recordedCap)"
            }
        }
    }

    @Synchronized
    fun tryWriteEvent(event: LogEvent): Boolean {
        val payload = codec.encodeToString(LogEvent.serializer(), event).toByteArray(StandardCharsets.UTF_8)
        val recordBytes = RECORD_HEADER_BYTES + payload.size
        if (payload.isEmpty() || recordBytes >= dataCapacity - RECORD_HEADER_BYTES) {
            incrementDropped()
            return false
        }

        var writePos = buffer.getInt(OFFSET_WRITE_POS)
        val readPos = buffer.getInt(OFFSET_READ_POS)
        val tailRemaining = dataCapacity - writePos

        if (tailRemaining < recordBytes) {
            val canWrap = readPos <= writePos && readPos > recordBytes
            if (!canWrap) {
                incrementDropped()
                return false
            }
            if (tailRemaining >= Int.SIZE_BYTES) {
                buffer.putInt(HEADER_BYTES + writePos, WRAP_MARKER_LEN)
            }
            writePos = 0
        } else {
            val freeContiguous = if (readPos > writePos) {
                readPos - writePos - 1
            } else {
                (dataCapacity - writePos) + readPos - 1
            }
            if (freeContiguous < recordBytes) {
                incrementDropped()
                return false
            }
        }

        val crc = CRC32().apply { update(payload) }.value.toInt()
        val absPos = HEADER_BYTES + writePos
        buffer.putInt(absPos, payload.size)
        buffer.putInt(absPos + Int.SIZE_BYTES, crc)
        val slice = buffer.duplicate().order(ByteOrder.LITTLE_ENDIAN)
        slice.position(absPos + RECORD_HEADER_BYTES)
        slice.put(payload)

        buffer.putInt(OFFSET_WRITE_POS, (writePos + recordBytes) % dataCapacity)
        return true
    }

    @Synchronized
    fun drainAvailable(maxEvents: Int = 128): List<LogEvent> {
        val drained = mutableListOf<LogEvent>()
        val writePos = buffer.getInt(OFFSET_WRITE_POS)
        var readPos = buffer.getInt(OFFSET_READ_POS)

        while (readPos != writePos && drained.size < maxEvents) {
            val tailRemaining = dataCapacity - readPos
            if (tailRemaining < Int.SIZE_BYTES) {
                readPos = 0
                continue
            }
            val len = buffer.getInt(HEADER_BYTES + readPos)
            if (len == WRAP_MARKER_LEN) {
                readPos = 0
                continue
            }
            if (len <= 0 || tailRemaining < RECORD_HEADER_BYTES + len) {
                readPos = writePos
                break
            }
            val expectedCrc = buffer.getInt(HEADER_BYTES + readPos + Int.SIZE_BYTES)
            val payload = ByteArray(len)
            val slice = buffer.duplicate().order(ByteOrder.LITTLE_ENDIAN)
            slice.position(HEADER_BYTES + readPos + RECORD_HEADER_BYTES)
            slice.get(payload)

            readPos = (readPos + RECORD_HEADER_BYTES + len) % dataCapacity
            val actualCrc = CRC32().apply { update(payload) }.value.toInt()
            if (actualCrc == expectedCrc) {
                drained += codec.decodeFromString(
                    LogEvent.serializer(),
                    String(payload, StandardCharsets.UTF_8),
                )
            } else {
                incrementDropped()
            }
        }

        buffer.putInt(OFFSET_READ_POS, readPos)
        return drained
    }

    @Synchronized
    fun droppedCount(): Long = buffer.getLong(OFFSET_DROPPED_COUNT)

    private fun incrementDropped() {
        buffer.putLong(OFFSET_DROPPED_COUNT, buffer.getLong(OFFSET_DROPPED_COUNT) + 1L)
    }

    companion object {
        private const val MAGIC_PMRB: Int = 0x504D5242
        private const val WRAP_MARKER_LEN: Int = -1
        private const val OFFSET_MAGIC: Int = 0
        private const val OFFSET_CAPACITY: Int = 4
        private const val OFFSET_WRITE_POS: Int = 8
        private const val OFFSET_READ_POS: Int = 12
        private const val OFFSET_DROPPED_COUNT: Int = 16
        const val HEADER_BYTES: Int = 24
        private const val RECORD_HEADER_BYTES: Int = 8
        private const val MIN_PAYLOAD_BYTES: Int = 256

        fun createNew(backingBuffer: ByteBuffer): SharedRingBufferChannel =
            SharedRingBufferChannel(backingBuffer, initializeHeader = true)

        fun attachExisting(backingBuffer: ByteBuffer): SharedRingBufferChannel =
            SharedRingBufferChannel(backingBuffer, initializeHeader = false)
    }
}
