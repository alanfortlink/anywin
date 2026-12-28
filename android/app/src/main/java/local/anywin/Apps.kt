// The apps installed on each server, kept on the phone so that the list opens at once.
package local.anywin

import android.content.Context
import android.graphics.Bitmap
import android.graphics.BitmapFactory
import java.io.ByteArrayInputStream
import java.io.File
import java.util.zip.GZIPInputStream

class RemoteApp(val id: String, val name: String, val keywords: String, val icon: Bitmap?, val on: Computer? = null) {
    fun matches(q: String): Boolean {
        val words = q.lowercase().split(' ').filter { it.isNotBlank() }
        val all = "$name $keywords $id".lowercase()
        return words.all { it in all }
    }
}

object Apps {
    private fun file(c: Context, on: Computer) = File(c.filesDir, on.file)

    fun load(c: Context, on: Computer): Pair<Int, List<RemoteApp>> {
        val d = try { file(c, on).readBytes() } catch (_: Exception) { return 0 to emptyList() }
        return try { (File(c.filesDir, on.file + ".sum").takeIf { it.exists() }?.readText()?.toInt() ?: crc(d)) to parse(d, on) } catch (_: Exception) { 0 to emptyList() }
    }
    fun keep(c: Context, on: Computer, sum: Int, d: ByteArray): List<RemoteApp> {
        val l = parse(d, on)
        val new = File(c.filesDir, on.file + ".new")
        new.writeBytes(d)
        new.renameTo(file(c, on))
        File(c.filesDir, on.file + ".sum").writeText("$sum")
        return l
    }
    private fun crc(d: ByteArray) = java.util.zip.CRC32().apply { update(d, 10, d.size - 10) }.value.toInt()

    private fun parse(d: ByteArray, on: Computer): List<RemoteApp> {
        val t = GZIPInputStream(ByteArrayInputStream(d)).readBytes()
        val icons = HashMap<String, Bitmap>()
        var rows = ""
        var at = 0
        var long: String? = null
        while (at + 512 <= t.size && t[at].toInt() != 0) {
            fun field(o: Int, n: Int) = String(t, at + o, n).substringBefore('\u0000')
            val size = field(124, 12).trim().toInt(8)
            val type = t[at + 156].toInt().toChar()
            val name = long ?: field(0, 100)
            long = null
            at += 512
            when {
                type == 'L' -> long = String(t, at, size).trimEnd('\u0000')
                name == "apps.tsv" -> rows = String(t, at, size)
                name.startsWith("icons/") -> BitmapFactory.decodeByteArray(t, at, size)?.let { icons[name.removePrefix("icons/").removeSuffix(".png")] = it }
            }
            at += (size + 511) / 512 * 512
        }
        return rows.lines().map { it.split('\t') }.filter { it.size >= 2 && it[0].isNotEmpty() }.map { RemoteApp(it[0], it[1], it.getOrElse(2) { "" }, icons[it[0]], on) }
    }
}
