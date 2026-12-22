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

/** kernel-patterns spec 16.17: the plugin's parser takes piece literals, lambda pieces and shape interfaces without an error. */
class PieceLiteralParseTest {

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
    fun `a piece literal, a lambda piece and a shape interface parse`() {
        val src = """
            package demo;
            @Shape
            public interface FoldPiece<E> {
                E identity();
                E lift(E v, int64 i) { return v; }
                E combine(E a, E b);
            }
            public final class Fold<piece extends FoldPiece<element>, element = float32> {
                public static int32 of(piece p) { return 1; }
            }
            public final class U {
                public static int32 run() {
                    float32 a = 2.0f;
                    int32 x = Fold.of<element: float32>(piece {
                        identity() => -3.4e38f;
                        lift(v, int64 i) => v * a;
                        combine(l, r) => l > r ? l : r;
                    });
                    int32 y = Fold.of(name: "square", (v) -> v * v);
                    int32 piece = 3;
                    if (piece >= 2) { piece = piece + 1; }
                    return x + y + piece;
                }
            }
        """.trimIndent()
        assertEquals(emptyList<String>(), errorsOf(src))
    }
}
