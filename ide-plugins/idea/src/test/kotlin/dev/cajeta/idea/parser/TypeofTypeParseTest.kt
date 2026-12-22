package dev.cajeta.idea.parser

import dev.cajeta.idea.parser.antlr.CajetaLexer
import dev.cajeta.idea.parser.antlr.CajetaParser
import org.antlr.v4.runtime.BaseErrorListener
import org.antlr.v4.runtime.CharStreams
import org.antlr.v4.runtime.CommonTokenStream
import org.antlr.v4.runtime.RecognitionException
import org.antlr.v4.runtime.Recognizer
import org.junit.Assert.assertEquals
import org.junit.Test

/** kernel-patterns spec 16.6, 16.17: the plugin's parser takes `typeof(T.method())` as a type, as an array and in a creator. */
class TypeofTypeParseTest {

    private fun errorsOf(src: String): List<String> {
        val errors = mutableListOf<String>()
        val listener = object : BaseErrorListener() {
            override fun syntaxError(
                r: Recognizer<*, *>?, sym: Any?, line: Int, col: Int,
                msg: String?, e: RecognitionException?,
            ) { errors += "$line:$col $msg" }
        }
        val lexer = CajetaLexer(CharStreams.fromString(src)).apply {
            removeErrorListeners(); addErrorListener(listener)
        }
        CajetaParser(CommonTokenStream(lexer)).apply {
            removeErrorListeners(); addErrorListener(listener)
        }.compilationUnit()
        return errors
    }

    @Test
    fun `a typeof type, an array of it and its creator parse`() {
        val src = """
            package demo;
            public final class Reader<R> {
                public typeof(R.identity()) last(int64 n) {
                    typeof(R.identity()) one = R.identity();
                    typeof(R.identity())[] all = heap typeof(R.identity())[n];
                    all[n - 1L] = one;
                    return all[n - 1L];
                }
            }
        """.trimIndent()
        assertEquals(emptyList<String>(), errorsOf(src))
    }
}
