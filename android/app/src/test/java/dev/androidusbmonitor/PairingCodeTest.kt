package dev.androidusbmonitor

import kotlin.system.exitProcess

private const val ALPHABET = "abcdefghijkmnpqrstuvwxyz23456789"
private const val CODES_TO_CHECK = 1000

private var failures = 0

private fun check(condition: Boolean, what: String) {
    if (!condition) {
        println("FAIL $what")
        failures++
    }
}

private fun aCodeHasSixteenCharactersThatCannotBeConfused() {
    val codes = (0 until CODES_TO_CHECK).map { newPairingCode() }
    check(codes.all { it.length == 16 }, "every code has 16 characters")
    check(codes.all { code -> code.all { it in ALPHABET } }, "and only ones without a look-alike")
    check(codes.flatMap { it.toList() }.toSet().size == ALPHABET.length, "and the whole alphabet is used")
}

private fun twoCodesDiffer() {
    check(newPairingCode() != newPairingCode(), "two screens never get the same code")
}

private fun aCodeIsShownInGroupsOfFour() {
    check(groupCode("k7mqx2hd9vwa3bnp") == "k7mq-x2hd-9vwa-3bnp", "the code is grouped the way the PC groups it")
}

fun main() {
    aCodeHasSixteenCharactersThatCannotBeConfused()
    twoCodesDiffer()
    aCodeIsShownInGroupsOfFour()
    if (failures > 0) {
        println("$failures pairing code checks failed")
        exitProcess(1)
    }
    println("pairing code tests passed")
}
