package net.pktito.app

import java.io.File
import org.json.JSONArray
import org.junit.Assert.assertEquals
import org.junit.Test
import org.junit.runner.RunWith
import org.robolectric.RobolectricTestRunner

/**
 * Transcribe again's models for a language and their dots (Redo), as the desktop's app.js has them
 * (redoModels, dotsOf): the most dots first, then one already here, then the smaller, the one
 * that made the transcript left out, and five dots within a word in a hundred of the best, then
 * 2.5, 5 and 10. The figures are the
 * desktop's comment's (app.js, STEPS): English 1.92% to the 2B's 1.68% is five, Greek nano's 8.4% to
 * 4.9% three.
 */
@RunWith(RobolectricTestRunner::class)
class RedoTest {
    private fun offer(
        name: String,
        bytes: Long,
        vararg measured: Pair<String, Double>,
        here: Boolean = false,
    ) =
        Offer(
            name,
            name,
            measured.map { it.first }.ifEmpty { listOf("en") },
            "",
            "cpu",
            if (here) Runs("cpu", File("$name.pkf"), null) else null,
            null,
            null,
            bytes,
            emptyList(),
            Part(File("$name.pkf"), bytes, ""),
            taken = 0,
            measured = measured.toMap(),
        )

    private val v2 = offer("v2", 624, "en" to 0.0192)
    private val ultra = offer("ultra", 647, "en" to 0.0175, "el" to 0.07, "pl" to 0.057)
    private val nano = offer("nano", 400, "en" to 0.0170, "el" to 0.084, "pl" to 0.056)
    private val big = offer("2b", 2000, "en" to 0.0168, "el" to 0.049, "pl" to 0.028)
    private val all = listOf(v2, ultra, nano, big)

    @Test
    fun englishIsFiveDotsForEveryModel() =
        assertEquals(listOf(5, 5, 5, 5), all.map { Redo.dots(all, it, "en") })

    @Test
    fun aModelThatMissesWordsShowsIt() {
        assertEquals(3, Redo.dots(all, nano, "el"))
        assertEquals(4, Redo.dots(all, ultra, "el"))
        assertEquals(3, Redo.dots(all, ultra, "pl"))
        assertEquals(3, Redo.dots(all, nano, "pl"))
    }

    @Test
    fun aModelNotMeasuredHasNone() = assertEquals(0, Redo.dots(all, v2, "el"))

    @Test
    fun amongFiveDotsTheSmallerFirstAndNotTheOneThatMadeIt() =
        assertEquals(
            listOf("v2", "ultra", "2b"),
            Redo.models(all, "en", "nano").map { it.name },
        )

    @Test
    fun amongFiveDotsOneHereFirst() {
        val here = offer("2b", 2000, "en" to 0.0168, here = true)
        assertEquals(
            listOf("2b", "v2", "ultra"),
            Redo.models(listOf(v2, ultra, nano, here), "en", "nano").map { it.name },
        )
    }

    @Test
    fun mostAccurateIsTheFewestErrorsNotTheFirst() {
        assertEquals(listOf(big), all.filter { Redo.best(all, it, "en") })
        assertEquals(false, Redo.best(all, v2, "el"))
    }

    @Test
    fun moreDotsFirstWhereTheyDiffer() =
        assertEquals(listOf("2b", "ultra"), Redo.models(all, "el", "nano").map { it.name })

    @Test
    fun twoShownOrDownToThePick() {
        val m = Redo.models(all, "en", "nano")
        assertEquals(2, Redo.shown(m, "v2", false).size)
        assertEquals(3, Redo.shown(m, "2b", false).size)
        assertEquals(3, Redo.shown(m, "2b", true).size)
    }

    @Test
    fun aMarkSaysItsUnheardSpeechOrItsLength() {
        val a =
            JSONArray(
                """[{"start":200,"end":290,"unheard":72,"kinds":["gap","sparse"]},
                {"start":400,"end":430,"unheard":0,"kinds":["loop"]}]"""
            )
        val m = Mark.parse(a)
        assertEquals("gap", m[0].kind)
        assertEquals(72.0, m[0].length, 0.0)
        assertEquals("loop", m[1].kind)
        assertEquals(30.0, m[1].length, 0.0)
    }
}
