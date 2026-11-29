package dev.androidusbmonitor

import java.net.InetAddress
import java.net.InetSocketAddress
import java.util.Random
import kotlin.system.exitProcess

private const val GARBAGE_BYTES = 512

private val PC_ADDRESS = InetAddress.getByAddress(byteArrayOf(192.toByte(), 168.toByte(), 1, 20))

private var failures = 0

private fun check(condition: Boolean, what: String) {
    if (!condition) {
        println("FAIL $what")
        failures++
    }
}

private fun parse(text: String) = text.toByteArray().let { parseFindReply(PC_ADDRESS, it, it.size) }

private fun theRequestIsWhatPcsListenFor() {
    check(findRequest().contentEquals("aum-find 1\n".toByteArray(Charsets.US_ASCII)), "the request is the protocol's line")
}

private fun aGoodReplyNamesThePc() {
    val pc = parse("aum-here 1\npc=Desk\npcId=3f2a\nport=27183\n")
    check(pc == FoundPc(InetSocketAddress(PC_ADDRESS, 27183), "3f2a", "Desk"), "a reply gives the PC's name, id and its address with the port it named: $pc")
}

private fun anythingElseIsIgnored() {
    check(parse("aum-here 2\npc=Desk\npcId=3f2a\nport=27183\n") == null, "a reply of another version is ignored")
    check(parse("aum-find 1\n") == null, "and so is another screen's request")
    check(parse("aum-here 1\npc=Desk\nport=27183\n") == null, "and a reply without a pcId")
    check(parse("aum-here 1\npc=Desk\npcId=\nport=27183\n") == null, "or with an empty one")
    check(parse("aum-here 1\npc=Desk\npcId=3f2a\nport=0\n") == null, "and a port below 1")
    check(parse("aum-here 1\npc=Desk\npcId=3f2a\nport=65536\n") == null, "or above 65535")
    check(parse("aum-here 1\npc=Desk\npcId=3f2a\nport=http\n") == null, "or not a number")
    check(parse("aum-here 1\npc=Desk\npcId=3f2a\n") == null, "or missing")
    val garbage = ByteArray(GARBAGE_BYTES).also { Random(5).nextBytes(it) }
    check(parseFindReply(PC_ADDRESS, garbage, garbage.size) == null, "and bytes that are no text at all")
}

fun main() {
    theRequestIsWhatPcsListenFor()
    aGoodReplyNamesThePc()
    anythingElseIsIgnored()
    if (failures > 0) {
        println("$failures pc finder checks failed")
        exitProcess(1)
    }
    println("pc finder tests passed")
}
