package com.wicam.app

import android.util.Log
import org.json.JSONObject
import java.io.BufferedInputStream
import java.io.BufferedOutputStream
import java.io.DataInputStream
import java.net.DatagramPacket
import java.net.DatagramSocket
import java.net.InetAddress
import java.net.InetSocketAddress
import java.net.Socket
import java.util.concurrent.LinkedBlockingQueue
import java.util.concurrent.TimeUnit
import java.util.concurrent.atomic.AtomicBoolean

class NetworkClient(
    private val onConnected: (serverIp: String, serverName: String) -> Unit,
    private val onDisconnected: (reason: String) -> Unit,
    private val onControlCommand: (json: JSONObject) -> Unit
) {
    companion object {
        private const val TAG = "WiCamNet"
        // Keep send queue small so latency never snowballs on Wi-Fi hiccups
        private const val MAX_QUEUE_SIZE = 12
    }

    private val running = AtomicBoolean(false)
    private val connected = AtomicBoolean(false)
    private val sendQueue = LinkedBlockingQueue<ByteArray>(MAX_QUEUE_SIZE)

    @Volatile var targetIp: String = ""
    @Volatile var targetPort: Int = Protocol.DEFAULT_TCP_PORT

    private var socket: Socket? = null
    private var mainThread: Thread? = null
    private var writerThread: Thread? = null
    private var readerThread: Thread? = null

    fun isConnected(): Boolean = connected.get()

    fun start(manualIp: String = "") {
        targetIp = manualIp.trim()
        if (running.getAndSet(true)) return

        mainThread = Thread({
            while (running.get()) {
                try {
                    var ip = targetIp
                    var port = targetPort
                    var serverName = ip

                    if (ip.isEmpty()) {
                        val discovered = discoverServer()
                        if (discovered == null) {
                            Thread.sleep(1000)
                            continue
                        }
                        ip = discovered.first
                        port = discovered.second
                        serverName = discovered.third
                    }

                    Log.i(TAG, "Connecting to $ip:$port ...")
                    val s = Socket()
                    s.tcpNoDelay = true
                    s.sendBufferSize = 256 * 1024
                    s.connect(InetSocketAddress(ip, port), 3500)
                    socket = s
                    connected.set(true)
                    sendQueue.clear()
                    onConnected(ip, serverName)

                    val out = BufferedOutputStream(s.getOutputStream(), 64 * 1024)
                    val input = DataInputStream(BufferedInputStream(s.getInputStream()))

                    startWriter(out)
                    startReader(input)

                    // Wait until disconnected
                    while (running.get() && connected.get()) {
                        sendPacket(Protocol.TYPE_HEARTBEAT, 0, System.nanoTime() / 1000L, ByteArray(0))
                        Thread.sleep(2000)
                    }
                } catch (e: Exception) {
                    Log.w(TAG, "Connection loop error: ${e.message}")
                } finally {
                    val wasConnected = connected.getAndSet(false)
                    closeSocket()
                    if (wasConnected) {
                        onDisconnected("连接已断开，正在重连...")
                    }
                    if (running.get()) {
                        try { Thread.sleep(1500) } catch (_: InterruptedException) {}
                    }
                }
            }
        }, "WiCam-NetMain").apply { start() }
    }

    fun stop() {
        running.set(false)
        connected.set(false)
        closeSocket()
        mainThread?.interrupt()
        writerThread?.interrupt()
        readerThread?.interrupt()
        mainThread = null
        writerThread = null
        readerThread = null
        sendQueue.clear()
    }

    fun sendPacket(type: Byte, flags: Int, timestampUs: Long, payload: ByteArray, length: Int = payload.size) {
        if (!connected.get()) return
        val pkt = Protocol.buildPacket(type, flags, timestampUs, payload, 0, length)
        if (!sendQueue.offer(pkt)) {
            // Queue full: drop oldest audio or non-keyframe to keep latency low
            if (type == Protocol.TYPE_VIDEO && (flags and Protocol.FLAG_KEYFRAME) != 0) {
                sendQueue.poll()
                sendQueue.offer(pkt)
            }
        }
    }

    fun sendJson(type: Byte, json: JSONObject) {
        val bytes = json.toString().toByteArray(Charsets.UTF_8)
        sendPacket(type, 0, System.nanoTime() / 1000L, bytes)
    }

    private fun startWriter(out: BufferedOutputStream) {
        writerThread = Thread({
            try {
                while (running.get() && connected.get()) {
                    val pkt = sendQueue.poll(500, TimeUnit.MILLISECONDS) ?: continue
                    out.write(pkt)
                    if (sendQueue.isEmpty()) {
                        out.flush()
                    }
                }
            } catch (e: Exception) {
                Log.w(TAG, "Writer error: ${e.message}")
                connected.set(false)
            }
        }, "WiCam-NetWriter").apply { start() }
    }

    private fun startReader(input: DataInputStream) {
        readerThread = Thread({
            val headerBuf = ByteArray(Protocol.HEADER_SIZE)
            try {
                while (running.get() && connected.get()) {
                    input.readFully(headerBuf)
                    val header = Protocol.parseHeader(headerBuf) ?: break
                    val payload = if (header.payloadLength > 0) {
                        ByteArray(header.payloadLength).also { input.readFully(it) }
                    } else {
                        ByteArray(0)
                    }
                    if (header.type == Protocol.TYPE_CONTROL && payload.isNotEmpty()) {
                        try {
                            val text = String(payload, Charsets.UTF_8)
                            onControlCommand(JSONObject(text))
                        } catch (e: Exception) {
                            Log.w(TAG, "Invalid control json: ${e.message}")
                        }
                    }
                }
            } catch (e: Exception) {
                Log.w(TAG, "Reader error: ${e.message}")
            } finally {
                connected.set(false)
            }
        }, "WiCam-NetReader").apply { start() }
    }

    private fun discoverServer(): Triple<String, Int, String>? {
        var ds: DatagramSocket? = null
        return try {
            ds = DatagramSocket()
            ds.broadcast = true
            ds.soTimeout = 1200

            val req = Protocol.DISCOVERY_REQUEST.toByteArray(Charsets.UTF_8)
            val bcastAddr = InetAddress.getByName("255.255.255.255")
            ds.send(DatagramPacket(req, req.size, bcastAddr, Protocol.DISCOVERY_PORT))

            val recvBuf = ByteArray(512)
            val resp = DatagramPacket(recvBuf, recvBuf.size)
            ds.receive(resp)
            val text = String(resp.data, 0, resp.length, Charsets.UTF_8).trim()
            if (text.startsWith(Protocol.DISCOVERY_RESPONSE_PREFIX)) {
                val parts = text.removePrefix(Protocol.DISCOVERY_RESPONSE_PREFIX).split("|")
                val port = parts.getOrNull(0)?.toIntOrNull() ?: Protocol.DEFAULT_TCP_PORT
                val name = parts.getOrNull(1) ?: resp.address.hostAddress ?: "PC"
                Triple(resp.address.hostAddress ?: return null, port, name)
            } else {
                null
            }
        } catch (_: Exception) {
            null
        } finally {
            try { ds?.close() } catch (_: Exception) {}
        }
    }

    private fun closeSocket() {
        try { socket?.close() } catch (_: Exception) {}
        socket = null
    }
}
