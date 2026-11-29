package dev.androidusbmonitor

import android.os.Process
import android.util.Log
import android.view.Surface
import java.nio.ByteBuffer
import java.nio.ByteOrder
import java.util.concurrent.Semaphore
import java.util.concurrent.TimeUnit
import kotlin.concurrent.thread

private const val TAG = "AndroidUsbMonitor"
private const val RECONNECT_DELAY_MS = 250L
// Pairing, a free monitor or a resumed PC can come at any moment, and the PC has no way to tell the screen.
private const val RETRY_DELAY_MS = 2000L
private const val QUIET_ROUND_DELAY_MS = 2000L
private const val CONNECT_TIMEOUT_MS = 1000
private const val HANDSHAKE_TIMEOUT_MS = 3000
// The PC builds the monitor between its Welcome and its Start.
private const val MONITOR_BUILD_TIMEOUT_MS = 30000
// The PC pings every 200 ms, but its own TCP takes about 10 s to give up on a dead link: leaving sooner would drop links it still holds.
private const val STREAM_SILENCE_TIMEOUT_MS = 10000

sealed interface ScreenState {
    data object Looking : ScreenState
    data class Pairing(val pcName: String) : ScreenState
    data class Starting(val pcName: String) : ScreenState
    data class Busy(val pcName: String, val shownOn: String) : ScreenState
    data class Paused(val pcName: String) : ScreenState
    data class Stopped(val pcName: String) : ScreenState
    data class Failed(val pcName: String, val detail: String) : ScreenState
    data object Streaming : ScreenState
}

private sealed interface LinkEnd {
    /** Nobody answered, or the PC could not prove itself: the next link is worth trying. */
    data object Unanswered : LinkEnd
    /** A PC took this screen, and then the link broke. */
    data object Broken : LinkEnd
    data class Goodbye(val values: Map<String, String>) : LinkEnd
}

class StreamSession(
    private val surface: Surface,
    private val hello: String,
    private val presentationDeadlineNs: Long,
    private val tunnelAudioSession: Int?,
    private val memory: ScreenMemory,
    private val onState: (ScreenState) -> Unit,
    private val onNetworkLink: (up: Boolean) -> Unit,
) {
    @Volatile private var stopped = false
    @Volatile private var connection: Connection? = null
    @Volatile private var state: ScreenState = ScreenState.Looking
    @Volatile private var takeOver = false
    private val taps = Semaphore(0)
    private val finder = PcFinder()

    private val worker = thread(name = "stream", isDaemon = true) {
        Process.setThreadPriority(Process.THREAD_PRIORITY_URGENT_DISPLAY)
        enter(ScreenState.Looking)
        while (!stopped) {
            when (val end = dialRound()) {
                LinkEnd.Unanswered -> {
                    enter(ScreenState.Looking)
                    waitForTap(if (finder.isQuiet) QUIET_ROUND_DELAY_MS else RECONNECT_DELAY_MS)
                }
                LinkEnd.Broken -> {
                    enter(ScreenState.Looking)
                    waitForTap(RECONNECT_DELAY_MS)
                }
                is LinkEnd.Goodbye -> answer(end.values)
            }
        }
    }

    /** The adb tunnel first, for the PC's developer commands; then every PC on the network, the most recently used first. */
    private fun dialRound(): LinkEnd {
        runCatching { Connection.open() }.getOrNull()?.let { tunnel ->
            val end = runLink(tunnel, null)
            if (end != LinkEnd.Unanswered) {
                return end
            }
        }
        val known = memory.knownPcs()
        // A stable sort, so that PCs this screen never used stay in the order they answered.
        val candidates = finder.find(known).sortedBy { pc -> known.indexOfFirst { it.pcId == pc.pcId }.takeIf { it >= 0 } ?: Int.MAX_VALUE }
        for (pc in candidates) {
            if (stopped) {
                break
            }
            val link = runCatching { Connection.connect(pc.address, CONNECT_TIMEOUT_MS) }
                .onFailure { Log.i(TAG, "cannot reach ${pc.address}: $it") }.getOrNull() ?: continue
            val end = runLink(link, pc)
            if (end != LinkEnd.Unanswered) {
                return end
            }
        }
        return LinkEnd.Unanswered
    }

    /** [found] is the PC a network link was dialled to, null for the adb tunnel. */
    private fun runLink(link: Connection, found: FoundPc?): LinkEnd {
        connection = link
        // stop() may have looked for a connection just before this one was set.
        if (stopped) {
            link.close()
        }
        var decoder: VideoDecoder? = null
        var audio: AudioPlayer? = null
        // Set once a PC answered through adb, or proved itself over the network. Until then a failing link says nobody is there.
        var reached = false
        var holdsNetworkLock = false
        val pongPayload = ByteBuffer.allocate(8).order(ByteOrder.LITTLE_ENDIAN)
        try {
            val packet = Packet()
            val greeting = if (link.overNetwork) {
                link.readTimeoutMs = HANDSHAKE_TIMEOUT_MS
                link.read(packet)
                if (packet.type != PacketType.CHALLENGE || packet.length != CHALLENGE_BYTES) {
                    return LinkEnd.Unanswered
                }
                ScreenGreeting(memory.code, packet.payload.copyOf(CHALLENGE_BYTES))
            } else {
                null
            }
            val askedToTakeOver = takeOver
            val helloText = buildString {
                append(hello)
                greeting?.let { append(it.helloLines) }
                if (askedToTakeOver) {
                    appendLine("takeOver=true")
                }
            }
            link.send(PacketType.HELLO, 0, helloText.toByteArray())
            while (!stopped) {
                link.read(packet)
                val arrivedNs = System.nanoTime()
                if (!link.overNetwork) {
                    reached = true
                } else if (!reached && packet.type != PacketType.WELCOME && packet.type != PacketType.GOODBYE) {
                    // Nothing but a proof or a refusal may come from a PC that has not proved itself.
                    return LinkEnd.Unanswered
                }
                when (packet.type) {
                    PacketType.WELCOME -> {
                        val welcome = parseKeyValues(String(packet.payload, 0, packet.length))
                        if (greeting != null) {
                            if (!greeting.isAnsweredBy(welcome)) {
                                Log.w(TAG, "${found?.address} does not know this screen's code")
                                return LinkEnd.Unanswered
                            }
                            reached = true
                            found?.let(memory::remember)
                            link.readTimeoutMs = MONITOR_BUILD_TIMEOUT_MS
                            // Held for this link only: taking it for every attempt would switch the radio's mode every two seconds
                            // while the screen waits to be paired.
                            onNetworkLink(true)
                            holdsNetworkLock = true
                        }
                        if (askedToTakeOver) {
                            takeOver = false
                        }
                        enter(ScreenState.Starting(welcome["pc"].orEmpty()))
                    }
                    PacketType.GOODBYE -> {
                        val said = parseKeyValues(String(packet.payload, 0, packet.length))
                        // Through adb, or once the PC has proved itself, a goodbye is what it says.
                        val goodbye = if (reached || greeting == null) said else greeting.believed(said)
                        if (askedToTakeOver && goodbye["reason"] == said["reason"]) {
                            takeOver = false
                        }
                        return LinkEnd.Goodbye(goodbye)
                    }
                    PacketType.START -> {
                        val start = parseKeyValues(String(packet.payload, 0, packet.length))
                        decoder = VideoDecoder(
                            surface,
                            start.getValue("codec"),
                            start.getValue("width").toInt(),
                            start.getValue("height").toInt(),
                            start.getValue("refreshHz").toFloat(),
                            start["decoder"],
                            presentationDeadlineNs,
                            tunnelAudioSession,
                            link,
                        ) { enter(ScreenState.Streaming) }
                        audio = start["sampleRate"]?.let { AudioPlayer(it.toInt()) }
                        link.readTimeoutMs = STREAM_SILENCE_TIMEOUT_MS
                        link.send(PacketType.READY, 0)
                    }
                    PacketType.VIDEO_FRAME -> decoder?.queueFrame(packet.payload, packet.length, packet.timestamp, packet.flags, arrivedNs)
                    PacketType.AUDIO_PCM -> audio?.write(packet.payload, packet.length)
                    PacketType.PING -> {
                        pongPayload.clear()
                        pongPayload.putLong(System.nanoTime())
                        link.send(PacketType.PONG, packet.timestamp, pongPayload.array())
                    }
                }
            }
        } catch (e: Exception) {
            Log.i(TAG, "connection ended: $e")
        } finally {
            connection = null
            link.close()
            decoder?.release()
            audio?.release()
            if (holdsNetworkLock) {
                onNetworkLink(false)
            }
        }
        return if (reached) LinkEnd.Broken else LinkEnd.Unanswered
    }

    private fun answer(goodbye: Map<String, String>) {
        val pc = goodbye["pc"].orEmpty()
        val next = when (val reason = goodbye["reason"].orEmpty()) {
            GOODBYE_UNPAIRED -> ScreenState.Pairing(pc)
            GOODBYE_BUSY -> ScreenState.Busy(pc, goodbye["detail"].orEmpty())
            GOODBYE_PAUSED -> ScreenState.Paused(pc)
            GOODBYE_STOPPED -> ScreenState.Stopped(pc)
            GOODBYE_FAILED -> ScreenState.Failed(pc, goodbye["detail"].orEmpty())
            else -> ScreenState.Failed(pc, reason)
        }
        enter(next)
        if (next is ScreenState.Stopped || next is ScreenState.Failed) {
            waitForTap()
        } else {
            waitForTap(RETRY_DELAY_MS)
        }
    }

    private fun enter(next: ScreenState) {
        // A tap answers what the screen showed when it was made, not what it shows next.
        taps.drainPermits()
        state = next
        onState(next)
    }

    // stop() releases a permit too, so these see it was stopped as soon as it was.
    private fun waitForTap(timeoutMs: Long) {
        if (!stopped) {
            taps.tryAcquire(timeoutMs, TimeUnit.MILLISECONDS)
        }
    }

    private fun waitForTap() {
        if (!stopped) {
            taps.acquire()
        }
    }

    fun userTapped() {
        if (state is ScreenState.Busy) {
            takeOver = true
        }
        taps.release()
    }

    fun stop() {
        stopped = true
        taps.release()
        connection?.close()
        worker.join()
    }
}
