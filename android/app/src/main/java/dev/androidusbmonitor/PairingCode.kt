package dev.androidusbmonitor

import android.content.Context
import java.net.InetAddress
import java.security.SecureRandom

// No l, o, 0 or 1, which look alike on a screen and on a keyboard. The PC refuses a typed code with any other character.
private const val CODE_ALPHABET = "abcdefghijkmnpqrstuvwxyz23456789"
private const val CODE_LENGTH = 16
private const val CODE_GROUP_LENGTH = 4

private const val PREFERENCES_NAME = "pairing"
private const val KEY_CODE = "code"
private const val KEY_PC_PREFIX = "pc:"

fun newPairingCode(): String {
    val random = SecureRandom()
    return String(CharArray(CODE_LENGTH) { CODE_ALPHABET[random.nextInt(CODE_ALPHABET.length)] })
}

fun groupCode(code: String): String = code.chunked(CODE_GROUP_LENGTH).joinToString("-")

data class KnownPc(val pcId: String, val name: String, val address: InetAddress, val lastUsedMs: Long)

/** What this screen remembers between runs: its own pairing code and the PCs that welcomed it. */
class ScreenMemory(context: Context) {
    private val preferences = context.getSharedPreferences(PREFERENCES_NAME, Context.MODE_PRIVATE)

    val code: String = preferences.getString(KEY_CODE, null) ?: newPairingCode().also { preferences.edit().putString(KEY_CODE, it).apply() }

    /** Most recently used first. */
    fun knownPcs(): List<KnownPc> = preferences.all.filterKeys { it.startsWith(KEY_PC_PREFIX) }.map { (key, value) ->
        val (lastUsedMs, address, name) = (value as String).split('\n', limit = 3)
        KnownPc(key.removePrefix(KEY_PC_PREFIX), name, InetAddress.getByName(address), lastUsedMs.toLong())
    }.sortedByDescending { it.lastUsedMs }

    fun remember(pc: FoundPc) {
        val value = "${System.currentTimeMillis()}\n${pc.address.address.hostAddress}\n${pc.name}"
        preferences.edit().putString(KEY_PC_PREFIX + pc.pcId, value).apply()
    }
}
