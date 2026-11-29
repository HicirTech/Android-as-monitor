package dev.androidusbmonitor

import java.net.DatagramPacket
import java.net.DatagramSocket
import java.net.Inet4Address
import java.net.InetAddress
import java.net.InetSocketAddress
import java.net.NetworkInterface
import java.net.SocketException
import java.net.SocketTimeoutException

private const val FIND_REQUEST = "aum-find 1\n"
private const val FIND_REPLY = "aum-here 1\n"
private const val REPLY_WAIT_NS = 300_000_000L
private const val NS_PER_MS = 1_000_000L
private const val MAX_REPLY_BYTES = 1500
private const val MAX_PORT = 65535
// A screen left open with no PC around should not broadcast twice a second for hours.
private const val ROUNDS_BEFORE_QUIET = 20

data class FoundPc(val address: InetSocketAddress, val pcId: String, val name: String)

fun findRequest(): ByteArray = FIND_REQUEST.toByteArray(Charsets.US_ASCII)

fun parseFindReply(from: InetAddress, data: ByteArray, length: Int): FoundPc? {
    val text = String(data, 0, length, Charsets.UTF_8)
    if (!text.startsWith(FIND_REPLY)) {
        return null
    }
    val reply = parseKeyValues(text.removePrefix(FIND_REPLY))
    val pcId = reply["pcId"]?.takeIf { it.isNotEmpty() } ?: return null
    val port = reply["port"]?.toIntOrNull()?.takeIf { it in 1..MAX_PORT } ?: return null
    return FoundPc(InetSocketAddress(from, port), pcId, reply["pc"].orEmpty())
}

/** Asks every network this screen is on, and every PC it remembers, which PCs are there. */
class PcFinder {
    private var roundsWithoutReply = 0

    val isQuiet get() = roundsWithoutReply >= ROUNDS_BEFORE_QUIET

    /**
     * The PCs that answered, one per pcId, in the order they answered. The wait ends early once a PC in [known] has answered:
     * that is the one this screen dials, so the others are not worth another quarter second before every picture.
     */
    fun find(known: List<KnownPc>): List<FoundPc> {
        val found = LinkedHashMap<String, FoundPc>()
        try {
            DatagramSocket().use { socket ->
                socket.broadcast = true
                val request = findRequest()
                for (target in broadcastAddresses() + known.map { it.address }) {
                    // A remembered PC on a network this screen is not on now cannot be reached, which is no reason to skip the rest.
                    runCatching { socket.send(DatagramPacket(request, request.size, target, STREAM_PORT)) }
                }
                val buffer = ByteArray(MAX_REPLY_BYTES)
                val endNs = System.nanoTime() + REPLY_WAIT_NS
                while (found.keys.none { id -> known.any { it.pcId == id } }) {
                    val leftMs = (endNs - System.nanoTime()) / NS_PER_MS
                    if (leftMs <= 0) {
                        break
                    }
                    socket.soTimeout = leftMs.toInt()
                    val reply = DatagramPacket(buffer, buffer.size)
                    try {
                        socket.receive(reply)
                    } catch (e: SocketTimeoutException) {
                        break
                    }
                    parseFindReply(reply.address, buffer, reply.length)?.let { found.putIfAbsent(it.pcId, it) }
                }
            }
        } catch (e: SocketException) {
            // Networks come and go under a screen that is being carried around; the next round asks again.
        }
        roundsWithoutReply = if (found.isEmpty()) roundsWithoutReply + 1 else 0
        return found.values.toList()
    }

    private fun broadcastAddresses(): List<InetAddress> =
        NetworkInterface.getNetworkInterfaces().toList()
            .filter { it.isUp && !it.isLoopback }
            .flatMap { it.interfaceAddresses }
            .filter { it.address is Inet4Address }
            .mapNotNull { it.broadcast }
}
