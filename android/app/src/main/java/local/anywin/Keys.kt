// Linux key codes for what a phone types. Positions are those of a US keyboard, as on the server.
package local.anywin

object Keys {
    const val ESC = 1; const val BACKSPACE = 14; const val TAB = 15; const val ENTER = 28; const val CTRL = 29; const val SHIFT = 42; const val ALT = 56
    const val UP = 103; const val LEFT = 105; const val RIGHT = 106; const val DOWN = 108; const val INSERT = 110; const val DELETE = 111; const val SUPER = 125
    const val HOME = 102; const val PAGEUP = 104; const val END = 107; const val PAGEDOWN = 109

    private val plain = HashMap<Char, Int>()
    private val shifted = HashMap<Char, Int>()
    init {
        fun row(from: Int, a: String, b: String) { a.forEachIndexed { i, c -> plain[c] = from + i }; b.forEachIndexed { i, c -> shifted[c] = from + i } }
        row(2, "1234567890-=", "!@#$%^&*()_+")
        row(16, "qwertyuiop[]", "QWERTYUIOP{}")
        row(30, "asdfghjkl;'`", "ASDFGHJKL:\"~")
        row(43, "\\zxcvbnm,./", "|ZXCVBNM<>?")
        plain[' '] = 57; plain['\n'] = ENTER; plain['\t'] = TAB
    }
    /** Key code, and whether it needs Shift. Null for what a US keyboard doesn't have. */
    fun of(c: Char): Pair<Int, Boolean>? = plain[c]?.let { it to false } ?: shifted[c]?.let { it to true }
}
