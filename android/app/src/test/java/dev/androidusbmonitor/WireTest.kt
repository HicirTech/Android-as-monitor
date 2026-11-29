package dev.androidusbmonitor

import java.io.EOFException
import java.net.InetAddress
import java.net.InetSocketAddress
import java.net.ServerSocket
import java.net.Socket
import java.net.SocketTimeoutException
import java.nio.ByteBuffer
import java.nio.ByteOrder
import kotlin.concurrent.thread
import kotlin.system.exitProcess

private const val HEADER_BYTES = 16
private const val JOIN_TIMEOUT_MS = 5000L
private const val READER_BLOCKS_AFTER_MS = 100L
private const val CONNECT_TIMEOUT_MS = 1000
private const val READ_TIMEOUT_MS = 200
// Room for a busy build machine to schedule the thread late.
private const val TIMING_SLACK_MS = 500
private const val NS_PER_MS = 1_000_000L
// Larger than a new Packet's buffer, so that it has to grow.
private const val LARGE_FRAME_BYTES = 600 * 1024

private val LOOPBACK = InetAddress.getLoopbackAddress()

private var failures = 0

private fun check(condition: Boolean, what: String) {
    if (!condition) {
        println("FAIL $what")
        failures++
    }
}

private fun freeAddress() = ServerSocket(0, 1, LOOPBACK).use { InetSocketAddress(LOOPBACK, it.localPort) }

private fun withLink(test: (pc: Socket, phone: Connection) -> Unit) {
    ServerSocket(0, 1, LOOPBACK).use { server ->
        val phone = Connection.connect(InetSocketAddress(LOOPBACK, server.localPort), CONNECT_TIMEOUT_MS)
        try {
            server.accept().use { pc -> test(pc, phone) }
        } finally {
            phone.close()
        }
    }
}

private fun aPacketFromThePcArrivesWhole() = withLink { pc, phone ->
    val payload = ByteArray(LARGE_FRAME_BYTES) { it.toByte() }
    val message = ByteBuffer.allocate(HEADER_BYTES + payload.size).order(ByteOrder.LITTLE_ENDIAN)
    message.put(PacketType.VIDEO_FRAME.toByte()).put(FLAG_KEYFRAME.toByte()).putShort(0).putInt(payload.size).putLong(42).put(payload)
    val writer = thread(isDaemon = true) { pc.getOutputStream().write(message.array()) }

    val packet = Packet()
    phone.read(packet)
    writer.join(JOIN_TIMEOUT_MS)
    check(packet.type == PacketType.VIDEO_FRAME && packet.flags == FLAG_KEYFRAME && packet.timestamp == 42L, "the header arrives as sent")
    check(packet.length == payload.size && packet.payload.copyOf(packet.length).contentEquals(payload), "and so does the payload")
}

private fun aPacketToThePcIsFramedTheSameWay() = withLink { pc, phone ->
    val payload = byteArrayOf(1, 2, 3)
    phone.send(PacketType.PONG, 42, payload)

    val received = ByteArray(HEADER_BYTES + payload.size)
    pc.getInputStream().readNBytes(received, 0, received.size)
    val view = ByteBuffer.wrap(received).order(ByteOrder.LITTLE_ENDIAN)
    check(received[0].toInt() == PacketType.PONG && view.getInt(4) == payload.size && view.getLong(8) == 42L, "the PC reads the header the protocol describes")
    check(received.copyOfRange(HEADER_BYTES, received.size).contentEquals(payload), "and then the payload")
}

private fun closingWakesAThreadBlockedReading() = withLink { _, phone ->
    val reader = thread(isDaemon = true) { runCatching { phone.read(Packet()) } }
    Thread.sleep(READER_BLOCKS_AFTER_MS)
    phone.close()
    reader.join(JOIN_TIMEOUT_MS)
    check(!reader.isAlive, "closing wakes the reader, because stopping a session waits for it")
}

private fun aPcThatLeavesEndsTheRead() = withLink { pc, phone ->
    pc.close()
    check(runCatching { phone.read(Packet()) }.exceptionOrNull() is EOFException, "a PC that leaves ends the read, so that the session waits for the next one")
}

private fun aSilentLinkEndsTheReadOnceItsTimeoutPasses() = withLink { _, phone ->
    phone.readTimeoutMs = READ_TIMEOUT_MS
    val startNs = System.nanoTime()
    val ended = runCatching { phone.read(Packet()) }.exceptionOrNull()
    val waitedMs = (System.nanoTime() - startNs) / NS_PER_MS
    check(ended is SocketTimeoutException, "a PC that falls silent ends the read, so that the screen does not keep its last frame forever")
    check(waitedMs in READ_TIMEOUT_MS until JOIN_TIMEOUT_MS, "and only once the timeout passed: $waitedMs ms")
}

private fun connectGivesUpWithinItsTimeoutWhenNothingListens() {
    val startNs = System.nanoTime()
    val dialled = runCatching { Connection.connect(freeAddress(), CONNECT_TIMEOUT_MS).close() }
    val waitedMs = (System.nanoTime() - startNs) / NS_PER_MS
    check(dialled.isFailure, "dialling a PC that is not there fails, so that the screen tries the next one")
    check(waitedMs <= CONNECT_TIMEOUT_MS + TIMING_SLACK_MS, "and within the connect timeout: $waitedMs ms")
}

fun main() {
    aPacketFromThePcArrivesWhole()
    aPacketToThePcIsFramedTheSameWay()
    closingWakesAThreadBlockedReading()
    aPcThatLeavesEndsTheRead()
    aSilentLinkEndsTheReadOnceItsTimeoutPasses()
    connectGivesUpWithinItsTimeoutWhenNothingListens()
    if (failures > 0) {
        println("$failures wire checks failed")
        exitProcess(1)
    }
    println("wire tests passed")
}
