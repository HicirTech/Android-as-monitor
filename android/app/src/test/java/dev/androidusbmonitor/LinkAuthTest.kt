package dev.androidusbmonitor

import kotlin.system.exitProcess

// The PC's tests check the same numbers, so that both ends agree on every byte that goes into a proof.
private const val CODE = "k7mqx2hd9vwa3bnp"
private const val SCREEN_PROOF = "39fc4f4ef3c653cd24897eed97a99c813acad43e253846b48e6e5d59c3dfb8b6"
private const val PC_PROOF = "fcdee870d46465e56c12d259a027390db737e26d208c4d3370b320c8949982ec"
// RFC 4231, test case 2.
private const val RFC_4231_KEY = "Jefe"
private const val RFC_4231_MESSAGE = "what do ya want for nothing?"
private const val RFC_4231_MAC = "5bdcc146bf60754e6a042426089575c75a003f089d2739839dec58b964ec3843"
private const val GREETINGS_TO_COMPARE = 100

private val CHALLENGE = ByteArray(32) { it.toByte() }
private val NONCE = ByteArray(32) { (it + 32).toByte() }

private var failures = 0

private fun check(condition: Boolean, what: String) {
    if (!condition) {
        println("FAIL $what")
        failures++
    }
}

private fun nonceOf(greeting: ScreenGreeting) = fromHex(parseKeyValues(greeting.helloLines).getValue("nonce"))!!

private fun theProofsMatchThePcs() {
    check(toHex(hmacSha256(RFC_4231_KEY.toByteArray(), RFC_4231_MESSAGE.toByteArray())) == RFC_4231_MAC, "HMAC-SHA256 gives the RFC's value")
    check(toHex(screenProof(CODE, CHALLENGE, NONCE)) == SCREEN_PROOF, "the screen's proof is the one the PC expects")
    check(toHex(pcProof(CODE, NONCE, CHALLENGE)) == PC_PROOF, "the PC's proof is the one the screen expects")
}

private fun theHelloCarriesTheScreensProof() {
    val greeting = ScreenGreeting(CODE, CHALLENGE)
    val hello = parseKeyValues(greeting.helloLines)
    check(hello["proof"] == toHex(screenProof(CODE, CHALLENGE, nonceOf(greeting))), "the hello proves the code for this challenge and nonce")
}

private fun onlyAPcThatKnowsTheCodeIsWelcome() {
    val greeting = ScreenGreeting(CODE, CHALLENGE)
    val rightProof = toHex(pcProof(CODE, nonceOf(greeting), CHALLENGE))
    check(greeting.isAnsweredBy(mapOf("pc" to "Desk", "proof" to rightProof)), "a Welcome with the right proof is accepted")
    check(!greeting.isAnsweredBy(mapOf("pc" to "Desk", "proof" to toHex(pcProof("aaaaaaaaaaaaaaaa", nonceOf(greeting), CHALLENGE)))), "one made with another code is refused")
    check(!greeting.isAnsweredBy(mapOf("pc" to "Desk", "proof" to toHex(pcProof(CODE, NONCE, CHALLENGE)))), "one recorded from another link is refused")
    check(!greeting.isAnsweredBy(mapOf("pc" to "Desk")), "one without a proof is refused")
    check(!greeting.isAnsweredBy(mapOf("pc" to "Desk", "proof" to "not hex")), "one with a malformed proof is refused")
    check(!greeting.isAnsweredBy(mapOf("pc" to "Desk", "proof" to rightProof.uppercase())), "one in upper-case hex is refused, as the protocol sends lower case")
}

private fun aGoodbyeIsBelievedOnlyWithProof() {
    val greeting = ScreenGreeting(CODE, CHALLENGE)
    val proven = mapOf("reason" to GOODBYE_STOPPED, "pc" to "Desk", "proof" to toHex(pcProof(CODE, nonceOf(greeting), CHALLENGE)))
    check(greeting.believed(proven) == proven, "a goodbye from the PC that holds the code is taken as it is")
    val unproven = greeting.believed(mapOf("reason" to GOODBYE_STOPPED, "pc" to "Stranger", "detail" to "tap me"))
    check(unproven == mapOf("reason" to GOODBYE_UNPAIRED, "pc" to "Stranger"), "one without proof only says that this PC does not know the screen: $unproven")
    check(greeting.believed(mapOf("reason" to GOODBYE_FAILED, "proof" to "00"))["reason"] == GOODBYE_UNPAIRED, "and so does one with a wrong proof")
}

private fun everyGreetingHasItsOwnNonce() {
    val nonces = (0 until GREETINGS_TO_COMPARE).map { toHex(nonceOf(ScreenGreeting(CODE, CHALLENGE))) }
    check(nonces.toSet().size == nonces.size, "two greetings never share a nonce, so that a recorded Welcome cannot be replayed")
}

private fun hexRoundTrips() {
    val bytes = ByteArray(256) { it.toByte() }
    check(fromHex(toHex(bytes))?.contentEquals(bytes) == true, "hex decodes back to the same bytes")
    check(toHex(byteArrayOf(0x0f, 0xa0.toByte())) == "0fa0", "and encodes in lower case")
    check(fromHex("abc") == null, "an odd length is malformed")
    check(fromHex("zz") == null, "and so are characters that are not hex")
}

fun main() {
    theProofsMatchThePcs()
    theHelloCarriesTheScreensProof()
    onlyAPcThatKnowsTheCodeIsWelcome()
    aGoodbyeIsBelievedOnlyWithProof()
    everyGreetingHasItsOwnNonce()
    hexRoundTrips()
    if (failures > 0) {
        println("$failures link auth checks failed")
        exitProcess(1)
    }
    println("link auth tests passed")
}
