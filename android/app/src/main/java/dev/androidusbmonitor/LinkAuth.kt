package dev.androidusbmonitor

import java.security.MessageDigest
import java.security.SecureRandom
import javax.crypto.Mac
import javax.crypto.spec.SecretKeySpec

private const val HMAC_SHA256 = "HmacSHA256"
private const val NONCE_BYTES = 32
private const val SCREEN_PROOF_LABEL = "aum screen"
private const val PC_PROOF_LABEL = "aum pc"
private const val HEX_DIGITS = "0123456789abcdef"

fun hmacSha256(key: ByteArray, vararg parts: ByteArray): ByteArray {
    val mac = Mac.getInstance(HMAC_SHA256)
    mac.init(SecretKeySpec(key, HMAC_SHA256))
    parts.forEach { mac.update(it) }
    return mac.doFinal()
}

fun toHex(bytes: ByteArray): String = bytes.joinToString("") { "%02x".format(it) }

/** Only lower-case hex, as both ends send it; anything else is null. */
fun fromHex(text: String): ByteArray? {
    if (text.length % 2 != 0) {
        return null
    }
    val bytes = ByteArray(text.length / 2)
    for (index in bytes.indices) {
        val high = HEX_DIGITS.indexOf(text[index * 2])
        val low = HEX_DIGITS.indexOf(text[index * 2 + 1])
        if (high < 0 || low < 0) {
            return null
        }
        bytes[index] = (high shl 4 or low).toByte()
    }
    return bytes
}

fun screenProof(code: String, challenge: ByteArray, nonce: ByteArray) = hmacSha256(code.toByteArray(Charsets.US_ASCII), SCREEN_PROOF_LABEL.toByteArray(), challenge, nonce)

fun pcProof(code: String, nonce: ByteArray, challenge: ByteArray) = hmacSha256(code.toByteArray(Charsets.US_ASCII), PC_PROOF_LABEL.toByteArray(), nonce, challenge)

/**
 * The screen's side of the first exchange on a link from the network. Both ends prove they know the pairing [code] without
 * sending it, and the nonce makes a recorded Welcome useless on any later link.
 */
class ScreenGreeting(private val code: String, private val challenge: ByteArray) {
    private val nonce = ByteArray(NONCE_BYTES).also { SecureRandom().nextBytes(it) }

    val helloLines = "nonce=${toHex(nonce)}\nproof=${toHex(screenProof(code, challenge, nonce))}\n"

    /** Whether a Welcome or a Goodbye comes from a PC that holds this screen's code. */
    fun isAnsweredBy(answer: Map<String, String>): Boolean {
        val proof = answer["proof"]?.let(::fromHex) ?: return false
        return MessageDigest.isEqual(proof, pcProof(code, nonce, challenge))
    }

    /**
     * A goodbye as far as it can be believed. Whoever cannot prove the code is at most a PC that does not know this screen,
     * whatever reason it gives: a stranger on the network must not be able to make the screen stop looking for its PC.
     */
    fun believed(goodbye: Map<String, String>): Map<String, String> =
        if (isAnsweredBy(goodbye)) goodbye else mapOf("reason" to GOODBYE_UNPAIRED, "pc" to goodbye["pc"].orEmpty())
}
