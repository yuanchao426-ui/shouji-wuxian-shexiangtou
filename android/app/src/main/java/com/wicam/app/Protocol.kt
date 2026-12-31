package com.wicam.app

import java.nio.ByteBuffer
import java.nio.ByteOrder

object Protocol {
    val MAGIC = byteArrayOf(0x57, 0x49, 0x43, 0x4D) // "WICM"
    const val HEADER_SIZE = 20

    const val TYPE_VIDEO: Byte = 0x01
    const val TYPE_AUDIO: Byte = 0x02
    const val TYPE_HEARTBEAT: Byte = 0x03
    const val TYPE_CONTROL: Byte = 0x04
    const val TYPE_DEVICE_INFO: Byte = 0x05

    const val FLAG_KEYFRAME: Int = 0x01
    const val FLAG_PORTRAIT: Int = 0x02

    const val DISCOVERY_PORT = 19527
    const val DEFAULT_TCP_PORT = 19528
    const val DISCOVERY_REQUEST = "WICAM_DISCOVER_V1"
    const val DISCOVERY_RESPONSE_PREFIX = "WICAM_SERVER_V1|"

    fun buildPacket(
        type: Byte,
        flags: Int,
        timestampUs: Long,
        payload: ByteArray,
        payloadOffset: Int = 0,
        payloadLength: Int = payload.size
    ): ByteArray {
        val buf = ByteBuffer.allocate(HEADER_SIZE + payloadLength).order(ByteOrder.BIG_ENDIAN)
        buf.put(MAGIC)
        buf.put(type)
        buf.put(flags.toByte())
        buf.putShort(0) // reserved
        buf.putLong(timestampUs)
        buf.putInt(payloadLength)
        if (payloadLength > 0) {
            buf.put(payload, payloadOffset, payloadLength)
        }
        return buf.array()
    }

    data class PacketHeader(
        val type: Byte,
        val flags: Int,
        val timestampUs: Long,
        val payloadLength: Int
    )

    fun parseHeader(header: ByteArray): PacketHeader? {
        if (header.size < HEADER_SIZE) return null
        if (header[0] != MAGIC[0] || header[1] != MAGIC[1] ||
            header[2] != MAGIC[2] || header[3] != MAGIC[3]
        ) {
            return null
        }
        val buf = ByteBuffer.wrap(header, 0, HEADER_SIZE).order(ByteOrder.BIG_ENDIAN)
        buf.position(4)
        val type = buf.get()
        val flags = buf.get().toInt() and 0xFF
        buf.short // reserved
        val ts = buf.long
        val len = buf.int
        if (len < 0 || len > 16 * 1024 * 1024) return null
        return PacketHeader(type, flags, ts, len)
    }
}
