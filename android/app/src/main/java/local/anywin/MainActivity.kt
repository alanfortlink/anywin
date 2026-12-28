package local.anywin

import android.app.Activity
import android.app.AlertDialog
import android.content.ClipData
import android.content.ClipboardManager
import android.content.Context
import android.content.Intent
import android.content.res.Configuration
import android.graphics.Bitmap
import android.graphics.Color
import android.graphics.drawable.GradientDrawable
import android.graphics.drawable.RippleDrawable
import android.os.Build
import android.os.Bundle
import android.os.Handler
import android.os.HandlerThread
import android.os.Looper
import android.text.Editable
import android.text.TextUtils
import android.text.TextWatcher
import android.util.Log
import android.view.Gravity
import android.view.Surface
import android.view.View
import android.view.ViewGroup
import android.view.WindowInsets
import android.view.WindowInsetsController
import android.view.inputmethod.InputMethodManager
import android.widget.BaseAdapter
import android.widget.Button
import android.widget.EditText
import android.widget.FrameLayout
import android.widget.GridView
import android.widget.HorizontalScrollView
import android.widget.ImageView
import android.widget.LinearLayout
import android.widget.PopupMenu
import android.widget.TextView
import android.widget.Toast
import java.nio.ByteBuffer
import java.util.zip.Inflater

private const val BACK = 0xFF14161C.toInt()
private const val CARD = 0xFF232733.toInt()
private const val TEXT = 0xFFE8EBF4.toInt()
private const val DIM = 0xFF9AA3B8.toInt()
private const val ACCENT = 0xFF7AA2F7.toInt()
private const val RED = 0xFFFF8A94.toInt()
private const val RED_CARD = 0xFF3B2730.toInt()
private const val SHEET = 0xFF1C1F28.toInt()

/** One server. Window ids in the app are number << 24 | the server's id. */
class Computer(val number: Int, val address: String, val port: Int, var token: Long) {
    var name = address
    var mac = false
    var link: Link? = null
    @Volatile var sound: Sound? = null
    var connected = false
    var elsewhere = false
    var failed = false
    var apps = emptyList<RemoteApp>()
    var appsSum = 0
    var wanted: Pair<Char, String>? = null
    var clip: String? = null                    // what its clipboard has from this phone, or the phone from it
    val seen = HashSet<Int>()
    val file get() = "apps-$address-$port.tgz"
}

class MainActivity : Activity(), StageEvents {
    private val ui = Handler(Looper.getMainLooper())
    private val prefs by lazy {
        getSharedPreferences("anywin", Context.MODE_PRIVATE).also { new ->
            // Phones paired under one of the app's earlier names must not have to scan again.
            if (new.all.isEmpty()) listOf("linwin", BuildConfig.OLD_PREFS).map { getSharedPreferences(it, Context.MODE_PRIVATE).all }.firstOrNull { "computers" in it || "address" in it }?.let { old ->
                val e = new.edit()
                for ((k, v) in old) when (v) { is String -> e.putString(k, v); is Int -> e.putInt(k, v); is Long -> e.putLong(k, v); is Float -> e.putFloat(k, v); is Boolean -> e.putBoolean(k, v) }
                e.commit()
            }
        }
    }
    @Volatile private var computers = emptyList<Computer>()
    private var filter: Computer? = null        // null: all of them
    private var choosing = false                // adding a computer
    private val wins = LinkedHashMap<Int, RemoteWindow>()
    private val popups = HashSet<Int>()
    private var current = 0
    private var expecting = 0.0                 // an app was just opened: its window may come to the front
    private val device by lazy { prefs.getLong("device", 0).let { d -> if (d != 0L) d else kotlin.random.Random.nextLong(1, Long.MAX_VALUE).also { prefs.edit().putLong("device", it).apply() } } }
    private fun of(id: Int) = computers.find { it.number == id ushr 24 }
    private val here get() = of(current)

    private lateinit var root: FrameLayout
    private lateinit var home: LinearLayout
    private lateinit var pairing: LinearLayout
    private lateinit var window: LinearLayout
    private lateinit var stage: Stage
    private lateinit var status: TextView
    private lateinit var search: EditText
    private lateinit var chips: LinearLayout
    private lateinit var chipsBox: View
    private lateinit var running: LinearLayout
    private lateinit var runningBox: View
    private lateinit var grid: GridView
    private lateinit var note: TextView
    private lateinit var keybar: View
    private lateinit var more: TextView             // brings the key bar back when the desktop has the whole screen
    private var keysWanted = false
    private val video = Video({ p -> ui.post { stage.shown(p); presented(p) } }, { id -> if (id != askedFor || nowMs() - askedAt > 800) { askedFor = id; askedAt = nowMs(); of(id)?.link?.askWhole(id and 0xffffff) } })
    private var askedFor = 0                    // on the video thread
    private var askedAt = 0.0

    private fun dp(v: Number) = (v.toFloat() * resources.displayMetrics.density).toInt()
    private fun round(color: Int, r: Int, press: Boolean = false) = GradientDrawable().apply { setColor(color); cornerRadius = dp(r).toFloat() }.let {
        if (press) RippleDrawable(android.content.res.ColorStateList.valueOf(0x33FFFFFF), it, null) else it
    }
    private fun text(s: String, size: Float, color: Int = TEXT) = TextView(this).apply { text = s; textSize = size; setTextColor(color) }

    // ---------- life ----------

    override fun onCreate(b: Bundle?) {
        super.onCreate(b)
        build()
        load()
        if (Build.VERSION.SDK_INT >= 33) onBackInvokedDispatcher.registerOnBackInvokedCallback(0) { back() }
        refresh()
        if (b == null) handle(intent)
    }
    @Deprecated("for Android 12 and older") @Suppress("DEPRECATION")
    override fun onBackPressed() = back()
    private fun back() { if (current != 0) leave() else if (choosing && computers.isNotEmpty()) { choosing = false; refresh() } else moveTaskToBack(true) }
    override fun onNewIntent(i: Intent) { super.onNewIntent(i); handle(i) }

    override fun onStart() { super.onStart(); connect() }
    override fun onStop() { super.onStop(); disconnect() }          // apps on the server keep running

    /** Computers are kept one to a line: address, port, key, system, name. */
    private fun load() {
        var t = prefs.getString("computers", null)
        if (t == null) t = prefs.getString("address", null)?.let { "$it ${prefs.getInt("port", 47810)} ${prefs.getLong("token", 0).toULong().toString(16)} linux " } ?: ""      // from before there could be several
        computers = t.lines().map { it.split(' ', limit = 5) }.filter { it.size == 5 }.mapIndexed { i, f ->
            Computer(i + 1, f[0], f[1].toInt(), f[2].toULong(16).toLong()).apply { mac = f[3] == "mac"; if (f[4].isNotEmpty()) name = f[4] }
        }
        // The list from before belongs to the first one.
        java.io.File(filesDir, "apps.tgz").let { if (it.exists()) computers.firstOrNull()?.let { c -> it.renameTo(java.io.File(filesDir, c.file)) } }
        for (c in computers) Apps.load(this, c).let { c.appsSum = it.first; c.apps = it.second }
        filter = computers.find { it.address == prefs.getString("filter", null) }
        save()
    }
    private fun save() = prefs.edit().putString("computers", computers.joinToString("\n") { "${it.address} ${it.port} ${it.token.toULong().toString(16)} ${if (it.mac) "mac" else "linux"} ${if (it.name == it.address) "" else it.name}" }).apply()

    private fun connect() { computers.forEach { if (it.link == null || it.elsewhere) connect(it) }; refresh() }
    private fun connect(c: Computer) {
        disconnect(c)
        c.elsewhere = false
        c.failed = false
        c.sound = Sound()
        c.link = Link(c.address, c.port, c.token, device, events(c)).also { it.start() }
    }
    private fun disconnect() = computers.forEach { disconnect(it) }
    private fun disconnect(c: Computer) {
        c.link?.stop(); c.link = null
        c.sound?.end(); c.sound = null
        c.connected = false
    }
    private fun remove(c: Computer) {
        if (here == c) leave()
        disconnect(c)
        wins.keys.filter { of(it) == c }.forEach { wins.remove(it) }
        java.io.File(filesDir, c.file).delete()
        computers = computers - c
        if (filter == c) filter = null
        save()
        refresh()
    }

    // ---------- pairing ----------

    /** anywin://pair/ADDRESS/PORT/KEY from a QR code, with three more parts for each other computer. */
    private fun handle(i: Intent?) {
        val u = i?.data ?: return
        i.data = null
        when (u.host) {
            // A web page could send this too, so ask.
            "pair" -> AlertDialog.Builder(this).setTitle("Connect to ${u.pathSegments.filterIndexed { n, _ -> n % 3 == 0 }.joinToString()}?").setMessage("Only if you just scanned AnyWin's code on your own computer.")
                .setPositiveButton("Connect") { _, _ -> pair(u.toString()) }.setNegativeButton("Cancel", null).show()
        }
    }
    private fun pair(code: String) {
        val new = code.trim().removePrefix("anywin://pair/").split('/').chunked(3).map { f ->
            val port = f.getOrNull(1)?.toIntOrNull()
            val token = f.getOrNull(2)?.toULongOrNull(16)
            if (f[0].matches(Regex("[0-9.]+")) && port in 1..65535 && token != null) Triple(f[0], port!!, token.toLong()) else null
        }
        if (!code.trim().startsWith("anywin://pair/") || null in new) {
            Toast.makeText(this, "That isn't an AnyWin code", Toast.LENGTH_LONG).show()
            return
        }
        for ((address, port, token) in new.filterNotNull()) {
            val c = computers.find { it.address == address && it.port == port }
            if (c == null) computers = computers + Computer((computers.maxOfOrNull { it.number } ?: 0) + 1, address, port, token)
            else if (c.token != token) { c.token = token; disconnect(c) }
        }
        save()
        choosing = false
        connect()
    }
    private fun scan() = startActivityForResult(Intent(this, Scan::class.java), 1)
    @Deprecated("the new way needs a library") override fun onActivityResult(n: Int, r: Int, d: Intent?) {
        val code = d?.getStringExtra("code")
        if (code != null) pair(code) else d?.getStringExtra("why")?.let { Toast.makeText(this, it, Toast.LENGTH_LONG).show() }
    }
    private fun paste() {
        val e = EditText(this).apply { hint = "anywin://pair/…"; isSingleLine = true }
        AlertDialog.Builder(this).setTitle("Paste the code").setMessage("In AnyWin on your computer: Connect a Phone, Copy Code. On Linux, anywin-pair shows it too.").setView(e)
            .setPositiveButton("Connect") { _, _ -> pair(e.text.toString()) }.setNegativeButton("Cancel", null).show()
    }

    // ---------- link ----------

    private fun events(c: Computer) = object : LinkEvents {
        private fun post(f: () -> Unit) = ui.post { if (c in computers) f() }
        override fun up() {
            c.sound?.reset()
            c.link?.send('V', Writer().u8(1))                       // phones decode 4:2:0 only
            post {
                c.connected = true
                c.failed = false
                c.clip = null
                c.seen.clear()
                c.link?.send('a', Writer().u32(c.appsSum))
                c.wanted?.let { (t, id) -> c.wanted = null; open(c, id, t) }
                refresh()
            }
        }
        override fun down() { post { c.connected = false; refresh() } }
        override fun unreachable() { post { c.connected = false; c.failed = true; refresh() } }
        override fun takenOver() { post { c.connected = false; c.elsewhere = true; if (here == c) leave(); refresh() } }
        override fun sound(r: Reader) { c.sound?.got(r) }
        override fun picture(p: Picture) = arrived(c, Picture(wide(p.win), p.type, p.key, p.w, p.h, p.pw, p.ph, p.input, p.data, p.at, p.end))
        private fun wide(id: Int) = if (id == 0) 0 else c.number shl 24 or (id and 0xffffff)

        override fun message(type: Char, r: Reader) {
            when (type) {
                'I' -> { val os = r.str(); val n = r.str(); post { c.mac = os == "mac"; if (n.isNotEmpty()) c.name = n.removeSuffix(".local"); save(); refresh() } }
                'E' -> { val s = String(r.rest()); post { Toast.makeText(this@MainActivity, s, Toast.LENGTH_LONG).show(); if (here == c && stage.waiting) leave() } }
                'W' -> {
                    val w = RemoteWindow(wide(r.u32()))
                    w.parent = wide(r.u32())
                    val f = r.u8()
                    w.dialog = f and 1 != 0; w.hidden = f and 2 != 0; w.away = f and 4 != 0
                    w.w = r.u16(); w.h = r.u16(); w.least = r.u16(); w.tall = r.u16()
                    val cls = r.str(); val title = r.str(); val app = r.str()
                    w.name = title.ifEmpty { cls }
                    w.app = app.ifEmpty { cls }
                    post { described(c, w) }
                }
                'P' -> { val id = wide(r.u32()); val p = wide(r.u32()); val x = r.u32(); val y = r.u32(); val w = r.u16(); val h = r.u16(); post { popups.add(id); if (p == current) stage.popup(id, x, y, w, h) } }
                'D' -> { val id = wide(r.u32()); post { if (popups.remove(id)) stage.gone(id) else closed(id) } }
                'S' -> post { wins.keys.filter { of(it) == c && it !in c.seen }.forEach { closed(it) }; if (here == c) show(current); refresh() }
                'F' -> { val id = wide(r.u32()); post { if (id in wins && (nowMs() - expecting < 20000 || wins[id]!!.parent == current && current != 0)) show(id) } }
                'T' -> { val s = String(r.rest()); post { computers.forEach { it.clip = null }; c.clip = s; getSystemService(ClipboardManager::class.java).setPrimaryClip(ClipData.newPlainText("AnyWin", s)) } }
                'A' -> {
                    val sum = r.u32()
                    if (r.left == 0) return
                    val l = try { Apps.keep(this@MainActivity, c, sum, r.rest()) } catch (e: Exception) { Log.w("anywin", "app list: $e"); return }
                    post { c.apps = l; c.appsSum = sum; refresh() }
                }
            }
        }
    }

    private fun described(c: Computer, w: RemoteWindow) {
        c.seen.add(w.id)
        val old = wins[w.id]
        if (old != null) { w.zoom = old.zoom; w.near = old.near; w.panX = old.panX; w.panY = old.panY } else w.zoom = prefs.getFloat("zoom " + w.app, 1f)
        wins[w.id] = w
        // Another device has it now. (Or it is being fetched from there, and the news is old.)
        if (w.id == current && w.hidden && nowMs() - expecting > 3000) { toast("${w.name} is on another device now"); leave() }
        else if (w.id == current) { if (old == null || old.dialog != w.dialog) show(w.id) else stage.win?.let { it.name = w.name; if (it.least != w.least || it.tall != w.tall) { it.least = w.least; it.tall = w.tall; if (it.desktop) stage.report() } } }
        else if (old == null && !w.hidden && (nowMs() - expecting < 20000 || w.parent != 0 && w.parent == current)) show(w.id)
        else if (!w.hidden && (old == null || old.hidden)) visible(w.id, false)     // only what is on screen is worth sending
        refresh()
    }
    private fun closed(id: Int) {
        val w = wins.remove(id)
        if (id == current) { val p = w?.parent ?: 0; if (p in wins) show(p) else leave() }
        refresh()
    }

    // ---------- windows ----------

    private fun visible(id: Int, on: Boolean) { send('v', Writer().u32(id).u8(if (on) 1 else 0)) }

    private fun open(c: Computer, id: String, type: Char) {
        expecting = nowMs()
        if (!c.connected) { c.wanted = type to id; if (c.link == null || c.elsewhere) connect(c); toast("Connecting to ${c.name}…"); return }
        c.link?.send(type, Writer().raw(id.toByteArray()))
        toast("Opening ${c.apps.find { it.id == id }?.name ?: id}…")
    }
    /** With several windows open, asks which. */
    private fun choose(a: RemoteApp) {
        val c = a.on ?: return
        val l = wins.values.filter { of(it.id) == c && !it.dialog && it.app.equals(a.id, true) }
        if (!c.connected || l.size < 2) { open(c, a.id, 'O'); return }
        AlertDialog.Builder(this).setTitle("Which ${a.name} window?").setItems((l.map { it.name + if (it.away) "  (on another device)" else "" } + "New Window").toTypedArray()) { _, i ->
            if (i < l.size) attach(l[i].id) else open(c, a.id, 'N')
        }.show()
    }
    private fun attach(id: Int) { expecting = nowMs(); send('A', Writer().u32(id)); show(id) }

    private fun show(id: Int) {
        val w = wins[id] ?: return
        if (current != 0 && current != id) { visible(current, false); remember() }
        current = id
        w.hidden = false
        // A Mac's keys have other names; their places are the same.
        held1[Keys.ALT]?.text = if (here?.mac == true) "Cmd" else "Alt"
        held1[Keys.SUPER]?.text = if (here?.mac == true) "Option" else "Super"
        keysWanted = false
        hideKeyboard(search)
        home.visibility = View.GONE
        window.visibility = View.VISIBLE
        arrange()
        video.show(id)
        stage.show(w)
        visible(id, true)
        send('f', Writer().u32(id))
        here?.link?.askWhole(id and 0xffffff)
        stage.report(true)
        stage.requestFocus()
        note.visibility = View.VISIBLE
        note.text = "Opening ${w.name}…"
        shareClipboard()
    }
    private fun remember() { stage.win?.let { prefs.edit().putFloat("zoom " + it.app, it.zoom).apply() } }
    private fun leave() {
        if (current != 0) { remember(); here?.link?.send('u'); here?.link?.send('f', Writer().u32(0)); visible(current, false) }
        current = 0
        expecting = 0.0
        hideKeyboard(stage)
        stage.show(null)
        window.visibility = View.GONE
        arrange()
        home.visibility = View.VISIBLE
        refresh()
    }

    // While sound plays, pictures wait for it, so lips match. Not just after a key or touch: then speed matters more.
    private val pictures = Handler(HandlerThread("pictures", android.os.Process.THREAD_PRIORITY_DISPLAY).apply { start() }.looper)
    private val held = ArrayDeque<Pair<Double, Picture>>()
    @Volatile private var actedAt = 0.0
    private fun arrived(c: Computer, p: Picture) {
        pictures.post {
            val now = nowMs()
            val d = if (now - actedAt < 2000) 0.0 else (c.sound?.delay ?: 0.0) - 80
            held.addLast(now + (if (d < 25) 0.0 else minOf(d, 500.0)) to p)
            release()
        }
    }
    private val release = Runnable { release() }
    private fun release() {
        pictures.removeCallbacks(release)
        while (held.isNotEmpty() && (nowMs() - actedAt < 2000 || held.first().first <= nowMs())) pass(held.removeFirst().second)
        if (held.isNotEmpty()) pictures.postDelayed(release, (held.first().first - nowMs()).toLong().coerceAtLeast(1))
    }
    private fun pass(p: Picture) {
        if (p.type != 1) { video.decode(p); return }
        val n = p.pw * p.ph
        if (n <= 0 || n > 8192 * 8192) return
        val d = ByteArray(n * 4)
        val z = Inflater()
        z.setInput(p.data, p.at, p.end - p.at)
        val got = try { z.inflate(d) } catch (_: Exception) { 0 }
        z.end()
        if (got != d.size) return
        for (i in 0 until n) { val t = d[i * 4]; d[i * 4] = d[i * 4 + 2]; d[i * 4 + 2] = t }        // BGRA to RGBA
        val b = Bitmap.createBitmap(p.pw, p.ph, Bitmap.Config.ARGB_8888)
        b.copyPixelsFromBuffer(ByteBuffer.wrap(d))
        ui.post { stage.popupPicture(p.win, b); presented(p) }
    }

    // ---------- input ----------

    override var inputNo = 0; private set
    private val inputs = ArrayDeque<Pair<Int, Double>>()
    private var delay = 0.0
    override fun nextInput(): Int {
        actedAt = nowMs()
        pictures.post(release)
        inputs.addLast(++inputNo to nowMs())
        if (inputs.size > 200) inputs.removeFirst()
        return inputNo
    }
    private fun presented(p: Picture) {
        if (p.win == current && note.visibility != View.GONE && !stats) note.visibility = View.GONE
        while (inputs.isNotEmpty() && inputs.first().first <= p.input) { val (n, t) = inputs.removeFirst(); if (n == p.input) delay = nowMs() - t }
    }
    /** About a window, whose id comes first; its top byte says which computer. */
    override fun send(type: Char, w: Writer) {
        val b = w.bytes()
        val c = if (b.size >= 4) computers.find { it.number == b[3].toInt() and 255 } else here
        if (b.size >= 4) b[3] = 0
        c?.link?.send(type, Writer(b.size).raw(b))
    }
    override fun surface(s: Surface?) = video.target(s)

    private val held1 = LinkedHashMap<Int, TextView>()      // Ctrl, Alt, Super in the key bar: for the next key
    private val armed = HashSet<Int>()
    private val down = HashSet<Int>()
    override fun key(code: Int, down: Boolean) {
        if (!down && code !in this.down) return
        if (down) this.down.add(code) else this.down.remove(code)
        val mod = code in intArrayOf(Keys.CTRL, Keys.SHIFT, Keys.ALT, Keys.SUPER, 54, 97, 100, 126)
        if (down && !mod) armed.forEach { raw(it, true) }
        raw(code, down)
        if (!down && !mod) { armed.forEach { raw(it, false) }; armed.clear(); held1.forEach { (_, v) -> mark(v, false) } }
    }
    private fun raw(code: Int, down: Boolean) { here?.link?.send('k', Writer().u32(if (down) nextInput() else inputNo).u32(code).u8(if (down) 1 else 0)) }
    private fun tap(k: Int) { key(k, true); key(k, false) }
    override fun type(text: String) {
        var rest = text
        while (rest.isNotEmpty()) {
            val k = Keys.of(rest[0])
            if (k != null) {
                if (k.second) raw(Keys.SHIFT, true)
                tap(k.first)
                if (k.second) raw(Keys.SHIFT, false)
                rest = rest.substring(1)
            } else {                                        // not on a US keyboard: paste it
                val n = rest.indexOfFirst { Keys.of(it) != null }.let { if (it < 0) rest.length else it }
                val s = rest.substring(0, n)
                here?.link?.send('t', Writer().raw(s.toByteArray()))
                here?.clip = null                                 // the phone's own goes back at the next chance
                raw(Keys.SHIFT, true); tap(Keys.INSERT); raw(Keys.SHIFT, false)
                rest = rest.substring(n)
            }
        }
    }

    private fun shareClipboard() {
        val on = here ?: return
        if (!hasWindowFocus() || !on.connected) return
        val c = getSystemService(ClipboardManager::class.java)
        if (c.primaryClipDescription?.let { it.hasMimeType("text/*") } != true) return
        val s = c.primaryClip?.getItemAt(0)?.coerceToText(this)?.toString() ?: return
        if (s == on.clip || s.isEmpty() || s.length > 1_000_000) return
        on.clip = s
        on.link?.send('t', Writer().raw(s.toByteArray()))
    }
    override fun onWindowFocusChanged(has: Boolean) { super.onWindowFocusChanged(has); if (has) shareClipboard() else here?.link?.send('u') }

    private fun keyboard() { stage.requestFocus(); getSystemService(InputMethodManager::class.java).let { if (root.rootWindowInsets.isVisibleIme()) hideKeyboard(stage) else it.showSoftInput(stage, 0) } }
    private fun WindowInsets.isVisibleIme() = if (Build.VERSION.SDK_INT >= 30) isVisible(WindowInsets.Type.ime()) else systemWindowInsetBottom > dp(120)
    // Asked the other way, the keyboard keeps waiting for a Back that then does nothing.
    private fun hideKeyboard(v: View) { if (Build.VERSION.SDK_INT >= 30) v.windowInsetsController?.hide(WindowInsets.Type.ime()) else getSystemService(InputMethodManager::class.java).hideSoftInputFromWindow(v.windowToken, 0) }

    /** On its side, the desktop gets the whole screen; the keys come with the keyboard or the small button. */
    private fun arrange() {
        val whole = wins[current]?.desktop == true && resources.configuration.orientation == Configuration.ORIENTATION_LANDSCAPE
        if (Build.VERSION.SDK_INT >= 30) window().insetsController?.let {
            it.systemBarsBehavior = WindowInsetsController.BEHAVIOR_SHOW_TRANSIENT_BARS_BY_SWIPE
            if (whole) it.hide(WindowInsets.Type.systemBars()) else it.show(WindowInsets.Type.systemBars())
        }
        val typing = root.rootWindowInsets?.isVisibleIme() == true
        keybar.visibility = if (!whole || keysWanted || typing) View.VISIBLE else View.GONE
        more.visibility = if (whole && !typing) View.VISIBLE else View.GONE
        more.text = if (keysWanted) "⌄" else "⌃"
        more.contentDescription = if (keysWanted) "Hide Keys" else "Show Keys"
    }
    override fun onConfigurationChanged(c: Configuration) { super.onConfigurationChanged(c); arrange() }

    // ---------- looks ----------

    private var stats = false
    private fun statsText(): String { val c = here ?: return ""; val l = c.link ?: return ""; return "network %.0f ms   to picture %.0f ms\nrepaired %d   resent %d   frames %d\n%s".format(l.rtt, delay, l.repaired, l.resent, video.frames, c.sound?.text ?: "") }
    private val everySecond = object : Runnable { override fun run() { if (!stats) return; note.visibility = View.VISIBLE; note.text = statsText(); ui.postDelayed(this, 500) } }
    private fun toast(s: String) = Toast.makeText(this, s, Toast.LENGTH_SHORT).show()

    private fun picture(id: Int, color: Int = TEXT) = ImageView(this).apply { setImageResource(id); setColorFilter(color); scaleType = ImageView.ScaleType.CENTER }

    /** ✕ asks what to close: the picture here, or the app there. */
    private fun close(w: RemoteWindow) {
        val c = of(w.id) ?: return
        if (w.desktop) { if (w.id == current) leave(); return }         // there is nothing to quit
        val app = c.apps.find { it.id.equals(w.app, true) }
        val several = wins.values.count { of(it.id) == c && it.app.equals(w.app, true) && it.parent == 0 && !it.dialog } > 1
        val d = android.app.Dialog(this, android.R.style.Theme_DeviceDefault_Dialog_NoActionBar)
        val sheet = LinearLayout(this).apply { orientation = LinearLayout.VERTICAL; background = round(SHEET, 28); setPadding(dp(16), dp(20), dp(16), dp(16)) }
        val top = LinearLayout(this).apply { gravity = Gravity.CENTER_VERTICAL; setPadding(dp(8), 0, dp(8), dp(16)) }
        top.addView(ImageView(this).apply { if (app?.icon != null) setImageBitmap(app.icon) else setImageResource(R.drawable.mark) }, LinearLayout.LayoutParams(dp(44), dp(44)).apply { marginEnd = dp(14) })
        top.addView(LinearLayout(this).apply {
            orientation = LinearLayout.VERTICAL
            addView(text(app?.name ?: w.name, 18f).apply { typeface = android.graphics.Typeface.DEFAULT_BOLD; isSingleLine = true; ellipsize = TextUtils.TruncateAt.END })
            addView(text("Running on ${c.name}", 14f, DIM).apply { isSingleLine = true; ellipsize = TextUtils.TruncateAt.END })
        }, LinearLayout.LayoutParams(0, -2, 1f))
        sheet.addView(top)
        fun choice(icon: Int, name: String, about: String, color: Int, card: Int, f: () -> Unit) = sheet.addView(LinearLayout(this).apply {
            gravity = Gravity.CENTER_VERTICAL; background = round(card, 18, true); setPadding(dp(16), dp(14), dp(16), dp(14))
            addView(picture(icon, color), LinearLayout.LayoutParams(dp(24), dp(24)).apply { marginEnd = dp(16) })
            addView(LinearLayout(context).apply {
                orientation = LinearLayout.VERTICAL
                addView(text(name, 16f, color).apply { typeface = android.graphics.Typeface.create("sans-serif-medium", android.graphics.Typeface.NORMAL) })
                addView(text(about, 13f, DIM))
            }, LinearLayout.LayoutParams(0, -2, 1f))
            setOnClickListener { d.dismiss(); f() }
        }, LinearLayout.LayoutParams(-1, -2).apply { bottomMargin = dp(10) })
        if (w.id == current) choice(R.drawable.stop_stream, "Stop Streaming", "Closes it on this phone. It keeps running on ${c.name}.", TEXT, CARD) { send('H', Writer().u32(w.id)); if (w.id == current) leave() }
        if (several) choice(R.drawable.window_close, "Close This Window", "Its other windows stay open.", TEXT, CARD) { send('X', Writer().u32(w.id)) }
        choice(R.drawable.quit, "Quit App", if (several) "Closes all its windows on ${c.name}." else "Closes it on ${c.name}.", RED, RED_CARD) { send('X', Writer().u32(w.id).u8(1)) }
        sheet.addView(text("Cancel", 16f, DIM).apply { gravity = Gravity.CENTER; background = round(SHEET, 18, true); setOnClickListener { d.dismiss() } }, LinearLayout.LayoutParams(-1, dp(48)))
        d.setContentView(sheet)
        d.window?.apply {
            setBackgroundDrawable(android.graphics.drawable.ColorDrawable(0))
            setGravity(Gravity.BOTTOM or Gravity.CENTER_HORIZONTAL)
            decorView.setPadding(0, 0, 0, 0)
            attributes = attributes.apply { y = dp(12); dimAmount = 0.6f }
            setLayout(minOf(root.width - dp(24), dp(440)), -2)
        }
        d.show()
    }

    private fun build() {
        root = FrameLayout(this).apply { setBackgroundColor(BACK) }
        stage = Stage(this, this)
        val fill = LinearLayout.LayoutParams(-1, 0, 1f)

        home = LinearLayout(this).apply { orientation = LinearLayout.VERTICAL }
        val top = LinearLayout(this).apply { gravity = Gravity.CENTER_VERTICAL; setPadding(dp(20), dp(16), dp(8), dp(8)) }
        val titles = LinearLayout(this).apply { orientation = LinearLayout.VERTICAL }
        titles.addView(text("AnyWin", 26f).apply { typeface = android.graphics.Typeface.DEFAULT_BOLD })
        status = text("", 14f, DIM)
        titles.addView(status)
        titles.setOnClickListener { connect() }
        top.addView(titles, LinearLayout.LayoutParams(0, -2, 1f))
        top.addView(text("⋮", 24f).apply {
            gravity = Gravity.CENTER
            contentDescription = "More"
            setOnClickListener { v -> PopupMenu(this@MainActivity, v).apply {
                menu.add(0, 0, 0, "Add a Computer…")
                computers.forEach { menu.add(0, it.number, 0, "Remove ${it.name}") }
                setOnMenuItemClickListener { i ->
                    val c = computers.find { it.number == i.itemId }
                    if (c == null) { choosing = true; refresh() }
                    else AlertDialog.Builder(this@MainActivity).setTitle("Remove ${c.name}?").setMessage("To use it here again you would have to scan its code.").setPositiveButton("Remove") { _, _ -> remove(c) }.setNegativeButton("Cancel", null).show()
                    true
                }
                show()
            } }
        }, LinearLayout.LayoutParams(dp(48), dp(48)))
        home.addView(top)
        search = EditText(this).apply {
            hint = "Search apps"; setHintTextColor(DIM); setTextColor(TEXT); textSize = 16f; isSingleLine = true
            background = round(CARD, 14); setPadding(dp(16), dp(12), dp(16), dp(12))
            imeOptions = android.view.inputmethod.EditorInfo.IME_ACTION_GO
            setOnEditorActionListener { _, _, _ -> found().firstOrNull()?.let { choose(it) }; true }
            addTextChangedListener(object : TextWatcher {
                override fun beforeTextChanged(s: CharSequence?, a: Int, b: Int, c: Int) {}
                override fun onTextChanged(s: CharSequence?, a: Int, b: Int, c: Int) {}
                override fun afterTextChanged(s: Editable?) { list.notifyDataSetChanged() }
            })
        }
        home.addView(search, LinearLayout.LayoutParams(-1, -2).apply { setMargins(dp(16), dp(4), dp(16), dp(8)) })
        chips = LinearLayout(this).apply { setPadding(dp(16), dp(2), dp(16), dp(6)) }
        chipsBox = HorizontalScrollView(this).apply { isHorizontalScrollBarEnabled = false; addView(chips) }
        home.addView(chipsBox)
        running = LinearLayout(this).apply { setPadding(dp(16), dp(4), dp(16), dp(8)) }
        runningBox = HorizontalScrollView(this).apply { isHorizontalScrollBarEnabled = false; addView(running) }
        home.addView(runningBox)
        grid = GridView(this).apply {
            numColumns = GridView.AUTO_FIT; columnWidth = dp(84); stretchMode = GridView.STRETCH_COLUMN_WIDTH; verticalSpacing = dp(8)
            setPadding(dp(8), dp(8), dp(8), dp(24)); clipToPadding = false; selector = android.graphics.drawable.ColorDrawable(0)
            adapter = list
            setOnItemClickListener { _, _, i, _ -> choose(found()[i]) }
            setOnItemLongClickListener { _, v, i, _ ->
                val a = found()[i]
                PopupMenu(this@MainActivity, v).apply { menu.add("Open a New Window"); setOnMenuItemClickListener { a.on?.let { open(it, a.id, 'N') }; true }; show() }
                true
            }
        }
        home.addView(grid, fill)

        pairing = LinearLayout(this).apply { orientation = LinearLayout.VERTICAL; gravity = Gravity.CENTER; setPadding(dp(32), dp(32), dp(32), dp(32)) }
        pairing.addView(ImageView(this).apply { setImageResource(R.drawable.mark) }, LinearLayout.LayoutParams(dp(140), dp(140)))
        pairing.addView(text("Connect to Your Computer", 24f).apply { gravity = Gravity.CENTER; typeface = android.graphics.Typeface.DEFAULT_BOLD })
        pairing.addView(text("On your Mac or Linux computer, open AnyWin and choose Connect a Phone. On Linux without a screen, run anywin-pair.\n\nThis phone needs Tailscale turned on.", 16f, DIM).apply { gravity = Gravity.CENTER; setPadding(0, dp(12), 0, dp(24)) })
        fun big(s: String, c: Int, t: Int, f: () -> Unit) = pairing.addView(Button(this).apply { text = s; isAllCaps = false; textSize = 16f; setTextColor(t); background = round(c, 14, true); setOnClickListener { f() } },
            LinearLayout.LayoutParams(dp(260), dp(52)).apply { topMargin = dp(10) })
        big("Scan the Code", ACCENT, BACK) { scan() }
        big("Paste the Code", CARD, TEXT) { paste() }

        window = LinearLayout(this).apply { orientation = LinearLayout.VERTICAL; visibility = View.GONE; setBackgroundColor(BACK) }
        val area = FrameLayout(this)
        area.addView(stage, -1, -1)
        note = text("", 13f).apply { background = round(0xCC000000.toInt(), 10); setPadding(dp(12), dp(8), dp(12), dp(8)); visibility = View.GONE }
        area.addView(note, FrameLayout.LayoutParams(-2, -2, Gravity.TOP or Gravity.END).apply { setMargins(dp(8), dp(8), dp(8), dp(8)) })
        more = text("⌃", 18f).apply { gravity = Gravity.CENTER; background = round(0x99232733.toInt(), 12, true); visibility = View.GONE; setOnClickListener { keysWanted = !keysWanted; arrange() } }
        area.addView(more, FrameLayout.LayoutParams(dp(44), dp(44), Gravity.BOTTOM or Gravity.END).apply { setMargins(dp(6), dp(6), dp(6), dp(6)) })
        window.addView(area, fill)
        val bar = LinearLayout(this).apply { setPadding(dp(6), dp(6), dp(6), dp(6)) }
        fun <V : View> key(v: V, wide: Int, say: String, f: (V) -> Unit) = v.apply {
            background = round(CARD, 12, true); contentDescription = say
            setOnClickListener { performHapticFeedback(android.view.HapticFeedbackConstants.KEYBOARD_TAP); f(this) }
            bar.addView(this, LinearLayout.LayoutParams(wide, dp(42)).apply { setMargins(dp(3), 0, dp(3), 0) })
        }
        fun small(s: String, say: String = s, f: (TextView) -> Unit) = key(text(s, 14f).apply {
            gravity = Gravity.CENTER; minWidth = dp(48); setPadding(dp(12), 0, dp(12), 0); typeface = android.graphics.Typeface.create("sans-serif-medium", android.graphics.Typeface.NORMAL)
        }, -2, say, f)
        fun small(icon: Int, say: String, f: (ImageView) -> Unit) = key(picture(icon), dp(48), say, f)
        small(R.drawable.keyboard, "Keyboard") { keyboard() }
        small("Esc") { tap(Keys.ESC) }
        small("Tab") { tap(Keys.TAB) }
        for ((s, k) in listOf("Ctrl" to Keys.CTRL, "Alt" to Keys.ALT, "Shift" to Keys.SHIFT, "Super" to Keys.SUPER))
            held1[k] = small(s) { v -> if (!armed.remove(k)) armed.add(k); mark(v, k in armed) }
        for ((i, k, say) in listOf(Triple(R.drawable.left, Keys.LEFT, "Left"), Triple(R.drawable.down, Keys.DOWN, "Down"), Triple(R.drawable.up, Keys.UP, "Up"), Triple(R.drawable.right, Keys.RIGHT, "Right")))
            small(i, say) { tap(k) }
        for ((s, k, say) in listOf(Triple("Home", Keys.HOME, "Home"), Triple("End", Keys.END, "End"), Triple("PgUp", Keys.PAGEUP, "Page Up"), Triple("PgDn", Keys.PAGEDOWN, "Page Down"), Triple("Del", Keys.DELETE, "Delete")))
            small(s, say) { tap(k) }
        small(R.drawable.more, "More") { v ->
            PopupMenu(this, v).apply {
                menu.add(0, 1, 0, "All Apps"); menu.add(0, 3, 0, if (stats) "Hide Statistics" else "Show Statistics")
                setOnMenuItemClickListener {
                    when (it.itemId) { 1 -> leave(); 3 -> { stats = !stats; if (stats) everySecond.run() else note.visibility = View.GONE } }
                    true
                }
                show()
            }
        }
        // Closing stays in sight, however far the keys are scrolled.
        val row = LinearLayout(this).apply { gravity = Gravity.CENTER_VERTICAL }
        row.addView(HorizontalScrollView(this).apply { isHorizontalScrollBarEnabled = false; isHorizontalFadingEdgeEnabled = true; setFadingEdgeLength(dp(28)); addView(bar) }, LinearLayout.LayoutParams(0, -2, 1f))
        row.addView(picture(R.drawable.close, RED).apply {
            background = round(RED_CARD, 12, true); contentDescription = "Close"
            setOnClickListener { performHapticFeedback(android.view.HapticFeedbackConstants.KEYBOARD_TAP); wins[current]?.let { close(it) } ?: leave() }
        }, LinearLayout.LayoutParams(dp(48), dp(42)).apply { setMargins(dp(6), 0, dp(9), 0) })
        keybar = row
        window.addView(keybar, LinearLayout.LayoutParams(-1, -2))

        for (v in listOf(home, pairing, window)) root.addView(v, -1, -1)
        root.setOnApplyWindowInsetsListener { v, i ->
            v.post { arrange() }                        // the keyboard came or went
            if (Build.VERSION.SDK_INT >= 30) {
                val s = i.getInsets(WindowInsets.Type.systemBars() or WindowInsets.Type.displayCutout() or WindowInsets.Type.ime())
                v.setPadding(s.left, s.top, s.right, s.bottom)
            } else @Suppress("DEPRECATION") v.setPadding(i.systemWindowInsetLeft, i.systemWindowInsetTop, i.systemWindowInsetRight, i.systemWindowInsetBottom)
            if (Build.VERSION.SDK_INT >= 30) WindowInsets.CONSUMED else @Suppress("DEPRECATION") i.consumeSystemWindowInsets()
        }
        setContentView(root)
        if (Build.VERSION.SDK_INT >= 30) window().setDecorFitsSystemWindows(false)
    }
    private fun window() = (this as Activity).window
    private fun mark(v: TextView, on: Boolean) { v.background = round(if (on) ACCENT else CARD, 12, true); v.setTextColor(if (on) BACK else TEXT) }

    private val shown get() = computers.filter { filter == null || it == filter }
    private fun found(): List<RemoteApp> {
        val q = search.text.toString()
        val all = shown.flatMap { it.apps }.filter { q.isBlank() || it.matches(q) }
        return if (shown.size > 1) all.sortedBy { it.name.lowercase() } else all
    }
    private val list = object : BaseAdapter() {
        override fun getCount() = if (::search.isInitialized) found().size else 0
        override fun getItem(i: Int) = found()[i]
        override fun getItemId(i: Int) = i.toLong()
        override fun getView(i: Int, old: View?, p: ViewGroup?): View {
            val v = old as? LinearLayout ?: LinearLayout(this@MainActivity).apply {
                orientation = LinearLayout.VERTICAL; gravity = Gravity.CENTER_HORIZONTAL; setPadding(dp(4), dp(8), dp(4), dp(8)); background = round(BACK, 14, true)
                addView(ImageView(context), LinearLayout.LayoutParams(dp(52), dp(52)))
                addView(text("", 13f).apply { gravity = Gravity.CENTER_HORIZONTAL; setLines(2); ellipsize = TextUtils.TruncateAt.END; setPadding(0, dp(6), 0, 0) }, LinearLayout.LayoutParams(-1, -2))
            }
            val a = found()[i]
            (v.getChildAt(0) as ImageView).let { if (a.icon != null) it.setImageBitmap(a.icon) else it.setImageResource(R.drawable.mark) }
            (v.getChildAt(1) as TextView).text = if (shown.size > 1) android.text.SpannableString("${a.name}\n${a.on?.name}").apply { setSpan(android.text.style.ForegroundColorSpan(DIM), a.name.length, length, 0) } else a.name
            return v
        }
    }

    private fun refresh() {
        val paired = computers.isNotEmpty() && !choosing
        pairing.visibility = if (paired) View.GONE else View.VISIBLE
        home.visibility = if (paired && current == 0) View.VISIBLE else View.GONE
        fun state(c: Computer) = when {
            c.connected -> "connected"
            c.elsewhere -> "in use in another AnyWin. Tap to use it here."
            c.failed -> "can't reach it"
            else -> "connecting…"
        }
        val off = computers.filter { !it.connected }
        status.text = when {
            off.isEmpty() -> "Connected"
            computers.size == off.size && off.all { it.failed } -> "Can't reach ${if (off.size > 1) "them" else off[0].name}. Is Tailscale on?"
            else -> off.joinToString("\n") { "${it.name}: ${state(it)}" }
        }
        if (current != 0 && here?.connected != true) { note.visibility = View.VISIBLE; note.text = "Reconnecting…" }
        chips.removeAllViews()
        for (c in listOf(null) + computers) chips.addView(text(c?.name ?: "All", 14f).apply {
            mark(this, c == filter)
            if (c != filter && c?.connected == false) setTextColor(DIM)
            setPadding(dp(14), dp(7), dp(14), dp(7))
            setOnClickListener { filter = c; prefs.edit().putString("filter", c?.address).apply(); refresh(); grid.setSelection(0) }
        }, LinearLayout.LayoutParams(-2, -2).apply { marginEnd = dp(8) })
        chipsBox.visibility = if (computers.size > 1) View.VISIBLE else View.GONE
        running.removeAllViews()
        val open = wins.values.filter { of(it.id) in shown && it.app != "anywin-screen" }
        for (w in open) {
            val a = of(w.id)?.apps?.find { it.id.equals(w.app, true) }
            running.addView(LinearLayout(this).apply {
                gravity = Gravity.CENTER_VERTICAL; background = round(CARD, 12, true); setPadding(dp(10), 0, 0, 0)
                a?.icon?.let { i -> addView(ImageView(context).apply { setImageBitmap(i) }, LinearLayout.LayoutParams(dp(24), dp(24)).apply { marginEnd = dp(8) }) }
                addView(text(w.name, 14f).apply { maxWidth = dp(180); isSingleLine = true; ellipsize = TextUtils.TruncateAt.END })
                addView(FrameLayout(context).apply {        // small to look at, big enough to hit
                    addView(picture(R.drawable.close, DIM).apply { background = round(0xFF343A4A.toInt(), 12); setPadding(dp(4), dp(4), dp(4), dp(4)); scaleType = ImageView.ScaleType.FIT_CENTER }, FrameLayout.LayoutParams(dp(24), dp(24), Gravity.CENTER))
                    contentDescription = "Close ${w.name}"
                    setOnClickListener { close(w) }
                }, LinearLayout.LayoutParams(dp(44), dp(44)).apply { marginStart = dp(2) })
                setOnClickListener { attach(w.id) }
            }, LinearLayout.LayoutParams(-2, -2).apply { marginEnd = dp(8) })
        }
        runningBox.visibility = if (open.isEmpty()) View.GONE else View.VISIBLE
        list.notifyDataSetChanged()
    }
}
