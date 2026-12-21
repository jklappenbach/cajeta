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

/** kernel-patterns spec 16.17: the plugin's parser takes named and defaulted template arguments without an error. */
class NamedTemplateArgumentParseTest {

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
    fun `named template arguments parse in a type, a creation and a call`() {
        val src = """
            package demo;
            public class Trio<first, second = Seven, third = Nine> {
                public Trio() { return; }
            }
            public final class U {
                public static int32 pick<left, right = Five>() { return 1; }
                public static int32 run() {
                    Trio<first: Five, third: Seven> a = heap Trio<Five, third: Seven>();
                    int32 x = 1;
                    int32 y = 2;
                    int32 z = x < y ? x : y;
                    return U.pick<right: Nine, left: Seven>() + z;
                }
            }
        """.trimIndent()
        assertEquals(emptyList<String>(), errorsOf(src))
    }
}
