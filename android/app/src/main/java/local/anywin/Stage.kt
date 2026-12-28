// Where a remote window is shown: its picture, its menus on top, and touch, mouse and keyboard for it.
package local.anywin

import android.annotation.SuppressLint
import android.content.Context
import android.graphics.Bitmap
import android.graphics.SurfaceTexture
import android.os.Handler
import android.os.Looper
import android.text.InputType
import android.view.HapticFeedbackConstants
import android.view.InputDevice
import android.view.KeyEvent
import android.view.MotionEvent
import android.view.Surface
import android.view.TextureView
import android.view.VelocityTracker
import android.view.View
import android.view.ViewConfiguration
import android.view.inputmethod.BaseInputConnection
import android.view.inputmethod.EditorInfo
import android.view.inputmethod.InputConnection
import android.widget.FrameLayout
import android.widget.ImageView
import android.widget.OverScroller
import kotlin.math.abs
import kotlin.math.hypot
import kotlin.math.max
import kotlin.math.min
import kotlin.math.roundToInt

class RemoteWindow(val id: Int) { var name = ""; var app = ""; var parent = 0; var dialog = false; var hidden = false; var away = false; var w = 0; var h = 0; var least = 0; var zoom = 1f
    var tall = 0                                        // with `least`, the shape of the desktop
    val desktop get() = app == "anywin-screen"         // shown whole, and looked at through a magnifier: see Stage
    var near = 1f; var panX = 0f; var panY = 0f         // how close, and which part is at the top left, in phone pixels
}

interface StageEvents {
    fun send(type: Char, w: Writer)
    fun nextInput(): Int
    val inputNo: Int
    fun key(code: Int, down: Boolean)
    fun type(text: String)
    fun surface(s: Surface?)
}

@SuppressLint("ViewConstructor", "ClickableViewAccessibility")
class Stage(c: Context, private val on: StageEvents) : FrameLayout(c) {
    private class Popup(val view: ImageView) { var x = 0; var y = 0; var w = 0; var h = 0; var ready = false }

    private val main = Handler(Looper.getMainLooper())
    private val frame = FrameLayout(c)                  // the visible part of the picture
    private val pic = TextureView(c)
    private val cover = View(c).apply { setBackgroundColor(0xFF14161C.toInt()) }     // hiding the picture instead would cost its surface
    private val popups = LinkedHashMap<Int, Popup>()
    private val density = resources.displayMetrics.density
    var win: RemoteWindow? = null; private set
    private var vw = 0; private var vh = 0; private var pw = 0; private var ph = 0      // as sent, in the server's pixels
    private var fit = 1f                                // phone pixels per pixel sent; 1 unless the app is too big
    private var sent = ""
    private var lookX = 0f; private var lookY = 0f      // last touched spot of the desktop, 0 to 1: kept in sight

    init {
        frame.clipChildren = true
        frame.addView(pic, LayoutParams(1, 1))
        addView(frame, LayoutParams(1, 1))
        addView(cover, LayoutParams(-1, -1))
        isFocusable = true
        isFocusableInTouchMode = true
        defaultFocusHighlightEnabled = false
        pic.surfaceTextureListener = object : TextureView.SurfaceTextureListener {
            override fun onSurfaceTextureAvailable(t: SurfaceTexture, w: Int, h: Int) = on.surface(Surface(t))
            override fun onSurfaceTextureSizeChanged(t: SurfaceTexture, w: Int, h: Int) {}
            override fun onSurfaceTextureDestroyed(t: SurfaceTexture): Boolean { on.surface(null); return true }
            override fun onSurfaceTextureUpdated(t: SurfaceTexture) {}
        }
    }

    /** Phone pixels to one of the app's: what the phone uses, or less, so that desktop apps have room. Pinching changes it. */
    private val scale: Float get() {
        if (win?.desktop == true) return DESK_SCALE
        val s = (min(density, min(width, height) / 540f) * (win?.zoom ?: 1f)).coerceIn(0.75f, 4f)
        val least = win?.least ?: 0                     // narrower than this the app refuses to be
        return if (least > 0) min(s, width.toFloat() / least).coerceAtLeast(0.5f) else s
    }

    fun show(w: RemoteWindow?) {
        stopFling()
        popups.values.forEach { removeView(it.view) }
        popups.clear()
        win = w
        vw = 0
        cover.visibility = VISIBLE
        sent = ""
        report()
    }

    // ---------- pictures ----------

    /** Nothing to see of it yet. */
    val waiting get() = cover.visibility == VISIBLE
    fun shown(p: Picture) {
        if (p.win != win?.id) return
        cover.visibility = GONE
        if (vw == p.w && vh == p.h && pw == p.pw && ph == p.ph) return
        vw = p.w; vh = p.h; pw = p.pw; ph = p.ph
        place()
    }
    fun popup(id: Int, x: Int, y: Int, w: Int, h: Int) {
        val p = popups.getOrPut(id) { Popup(ImageView(context).apply { scaleType = ImageView.ScaleType.FIT_XY; elevation = 8 * density; outlineProvider = null }) }
        p.x = x; p.y = y; p.w = w; p.h = h
        if (p.ready) place()
    }
    fun popupPicture(id: Int, b: Bitmap) {
        val p = popups[id] ?: return
        p.view.setImageBitmap(b)
        if (!p.ready) { p.ready = true; addView(p.view, LayoutParams(1, 1)) }
        place()
    }
    fun gone(id: Int) { popups.remove(id)?.let { removeView(it.view) } }
    fun hasPopup() = popups.isNotEmpty()

    private val unit get() = fit * scale * (win?.takeIf { it.desktop }?.near ?: 1f)     // phone pixels per unit of the app
    private fun put(v: View, x: Float, y: Float, w: Float, h: Float) {
        val l = v.layoutParams
        val nw = max(1, w.roundToInt()); val nh = max(1, h.roundToInt())
        if (l.width != nw || l.height != nh) { l.width = nw; l.height = nh; v.layoutParams = l }
        v.translationX = x.roundToInt().toFloat(); v.translationY = y.roundToInt().toFloat()
    }
    private fun place() {
        if (vw == 0 || width == 0) { put(pic, 0f, 0f, max(1, width).toFloat(), max(1, height).toFloat()); return }
        fit = min(width.toFloat() / vw, height.toFloat() / vh)
        if (win?.desktop == true) { look(); return }
        fit = min(1f, fit)
        frame.scaleX = 1f; frame.scaleY = 1f
        val x = (width - vw * fit) / 2
        val y = if (win?.dialog == true) (height - vh * fit) / 2 else 0f
        put(frame, x, y, vw * fit, vh * fit)
        put(pic, 0f, 0f, pw * fit, ph * fit)
        for (p in popups.values) if (p.ready) {
            // Never past the edge: there is no way to reach it there.
            val w = p.w * unit; val h = p.h * unit
            put(p.view, (x + p.x * unit).coerceIn(0f, max(0f, width - w)), (y + p.y * unit).coerceIn(0f, max(0f, height - h)), w, h)
        }
    }

    /** Puts the chosen part of the desktop on screen, without leaving it. */
    private fun look() {
        val t = win ?: return
        if (vw == 0 || width == 0) return
        t.near = t.near.coerceIn(1f, max(1f, 3f / fit))         // up to three phone pixels for one of the picture's
        val w = vw * fit * t.near; val h = vh * fit * t.near
        t.panX = if (w <= width) (width - w) / 2 else t.panX.coerceIn(width - w, 0f)
        t.panY = if (h <= height) (height - h) / 2 else t.panY.coerceIn(height - h, 0f)
        put(frame, t.panX, t.panY, vw * fit, vh * fit)
        put(pic, 0f, 0f, pw * fit, ph * fit)
        frame.pivotX = 0f; frame.pivotY = 0f
        frame.scaleX = t.near; frame.scaleY = t.near
    }
    /** The phone was turned or its keyboard came up: the same size, and what was touched last stays in sight. */
    private fun relook(ow: Int, oh: Int) {
        val t = win ?: return
        if (!t.desktop || vw == 0 || ow == 0 || width == 0) return
        val old = min(ow.toFloat() / vw, oh.toFloat() / vh)
        fit = min(width.toFloat() / vw, height.toFloat() / vh)
        if (t.near > 1.01f || (width == ow && height < oh)) t.near *= old / fit
        val w = vw * fit * t.near; val h = vh * fit * t.near; val edge = 48 * density
        val x = lookX * w; val y = lookY * h
        t.panX = t.panX.coerceIn(min(edge, width / 2f) - x, max(width - edge, width / 2f) - x)
        t.panY = t.panY.coerceIn(min(edge, height / 2f) - y, max(height - edge, height / 2f) - y)
    }

    /** Tells the server how big the window should be, and how sharp. */
    private val reportSoon = Runnable { report() }
    override fun onSizeChanged(w: Int, h: Int, ow: Int, oh: Int) {
        super.onSizeChanged(w, h, ow, oh)
        main.removeCallbacks(reportSoon)
        main.postDelayed(reportSoon, if (ow == 0) 0 else 120)       // the keyboard slides in
        relook(ow, oh)
        main.post { place() }
    }
    fun report(force: Boolean = false) {
        val t = win ?: return
        if (width == 0 || height == 0) return
        if (t.desktop) {                                // always whole, in its own shape
            val h = if (t.least > 0 && t.tall > 0) DESK_WIDTH * t.tall / t.least else DESK_WIDTH * 9 / 16
            val now = "${t.id} desktop $h"
            if (!force && now == sent) return
            sent = now
            on.send('R', Writer().u32(t.id).u16(DESK_WIDTH).u16(h).u16((DESK_SCALE * 120).toInt()).u32(0).u32(0).u32(DESK_WIDTH).u32(h))
            return
        }
        val s = scale
        val lw = (width / s).toInt(); val lh = (height / s).toInt()
        val w = if (t.dialog && t.w > 0) t.w else lw
        val h = if (t.dialog && t.h > 0) t.h else lh
        val now = "${t.id} $w $h $s $lw $lh"
        if (!force && now == sent) return
        sent = now
        on.send('R', Writer().u32(t.id).u16(w).u16(h).u16((s * 120).toInt()).u32(0).u32(0).u32(lw).u32(lh))
    }

    // ---------- pointer ----------

    private class Spot(val id: Int, val x: Float, val y: Float)
    private fun spot(x: Float, y: Float): Spot? {
        for ((id, p) in popups.entries.reversed()) {
            val v = p.view
            if (p.ready && x >= v.translationX && y >= v.translationY && x < v.translationX + v.width && y < v.translationY + v.height)
                return Spot(id, (x - v.translationX) / unit, (y - v.translationY) / unit)
        }
        val w = win ?: return null
        return Spot(w.id, (x - frame.translationX) / unit, (y - frame.translationY) / unit)
    }
    private fun move(x: Float, y: Float) { spot(x, y)?.let { on.send('p', Writer().u32(it.id).f32(it.x).f32(it.y)) } }
    private fun button(x: Float, y: Float, b: Int, down: Boolean) {
        spot(x, y)?.let { on.send('b', Writer().u32(it.id).f32(it.x).f32(it.y).u16(b).u8(if (down) 1 else 0).u32(if (down) on.nextInput() else on.inputNo)) }
    }
    private fun click(x: Float, y: Float, b: Int) { button(x, y, b, true); button(x, y, b, false) }
    /** Finger travel in phone pixels; content follows it. */
    private fun scroll(x: Float, y: Float, dx: Float, dy: Float, stop: Boolean) {
        spot(x, y)?.let { on.send('s', Writer().u32(it.id).f32(it.x).f32(it.y).f32(-dx / unit).f32(-dy / unit).u16(0).u16(0).u8(5 or if (stop) 2 else 0).u32(on.nextInput())) }
    }

    private enum class Mode { NONE, WAIT, SCROLL, DRAG, PINCH, LEFT, DONE }
    private var mode = Mode.NONE
    private var x0 = 0f; private var y0 = 0f; private var xl = 0f; private var yl = 0f
    private var tapAt = 0L; private var tapX = 0f; private var tapY = 0f
    private var apart = 0f; private var pinch = 1f
    private var nearAt = 1f; private var gripX = 0f; private var gripY = 0f     // when two fingers came down: how close, and what was between them
    private fun gap(e: MotionEvent) = hypot(e.getX(1) - e.getX(0), e.getY(1) - e.getY(0))
    private fun grip(e: MotionEvent) {
        val t = win ?: return
        apart = gap(e)
        nearAt = t.near
        gripX = ((e.getX(0) + e.getX(1)) / 2 - t.panX) / t.near; gripY = ((e.getY(0) + e.getY(1)) / 2 - t.panY) / t.near
    }
    /** Two fingers on the desktop move the view and its size together: what was between them stays there. */
    private fun magnify(e: MotionEvent) {
        val t = win ?: return
        if (vw == 0) return
        if (apart > 0) t.near = (nearAt * gap(e) / apart).coerceIn(1f, max(1f, 3f / fit))
        t.panX = (e.getX(0) + e.getX(1)) / 2 - gripX * t.near
        t.panY = (e.getY(0) + e.getY(1)) / 2 - gripY * t.near
        look()
        lookX = (width / 2f - t.panX) / (vw * unit / scale); lookY = (height / 2f - t.panY) / (vh * unit / scale)
    }
    private val slop = ViewConfiguration.get(c).scaledTouchSlop
    private var velocity: VelocityTracker? = null
    private val fling = OverScroller(c)
    private var flingX = 0; private var flingY = 0
    private val long = Runnable {
        if (mode != Mode.WAIT) return@Runnable
        mode = Mode.DONE
        performHapticFeedback(HapticFeedbackConstants.LONG_PRESS)
        click(x0, y0, 0x111)
    }

    override fun onInterceptTouchEvent(e: MotionEvent) = true
    override fun onTouchEvent(e: MotionEvent): Boolean {
        if (win == null) return true
        requestFocus()
        if (e.isFromSource(InputDevice.SOURCE_MOUSE)) return mouse(e)
        velocity?.addMovement(e)
        val x = e.x; val y = e.y
        when (e.actionMasked) {
            MotionEvent.ACTION_DOWN -> {
                val flung = stopFling()
                velocity?.recycle()
                velocity = VelocityTracker.obtain().apply { addMovement(e) }
                x0 = x; y0 = y; xl = x; yl = y
                if (win!!.desktop && vw > 0) { lookX = (x - frame.translationX) / (vw * unit / scale); lookY = (y - frame.translationY) / (vh * unit / scale) }
                if (e.eventTime - tapAt < 300 && hypot(x - tapX, y - tapY) < 24 * density) {    // tap, then press again: a double click, or a drag
                    mode = Mode.DRAG
                    button(x, y, 0x110, true)
                } else {
                    mode = if (flung) Mode.DONE else Mode.WAIT
                    main.postDelayed(long, 420)
                }
                tapAt = 0
            }
            MotionEvent.ACTION_POINTER_DOWN -> if (e.pointerCount == 2 && (mode == Mode.WAIT || mode == Mode.SCROLL || mode == Mode.DONE)) {
                main.removeCallbacks(long)
                if (mode == Mode.SCROLL) scroll(x0, y0, 0f, 0f, true)
                mode = Mode.PINCH
                grip(e)
                pinch = 1f
            }
            MotionEvent.ACTION_MOVE -> when (mode) {
                Mode.WAIT, Mode.DONE -> if (hypot(x - x0, y - y0) > slop && (mode == Mode.WAIT || tapAt == 0L && !main.hasCallbacks(long))) {
                    if (mode == Mode.WAIT) { main.removeCallbacks(long); mode = Mode.SCROLL; xl = x; yl = y }
                } else if (mode == Mode.DONE && hypot(x - x0, y - y0) > slop) { main.removeCallbacks(long); mode = Mode.SCROLL; xl = x; yl = y }
                Mode.SCROLL -> { scroll(x0, y0, x - xl, y - yl, false); xl = x; yl = y }
                Mode.DRAG -> move(x, y)
                Mode.PINCH -> if (win!!.desktop) { if (e.pointerCount == 2) magnify(e) } else if (e.pointerCount >= 2 && apart > 0) {
                    val z = win!!.zoom
                    pinch = (hypot(e.getX(1) - e.getX(0), e.getY(1) - e.getY(0)) / apart).coerceIn(0.4f / z, 2.5f / z)
                    frame.pivotX = 0f; frame.pivotY = 0f
                    frame.scaleX = pinch; frame.scaleY = pinch
                }
                else -> {}
            }
            MotionEvent.ACTION_POINTER_UP -> if (mode == Mode.PINCH && win!!.desktop) mode = Mode.LEFT      // the last finger does nothing more
            MotionEvent.ACTION_UP, MotionEvent.ACTION_CANCEL -> {
                main.removeCallbacks(long)
                val up = e.actionMasked == MotionEvent.ACTION_UP
                when (mode) {
                    Mode.WAIT -> if (up) { click(x, y, 0x110); tapAt = e.eventTime; tapX = x; tapY = y }
                    Mode.DRAG -> button(x, y, 0x110, false)
                    Mode.SCROLL -> {
                        velocity!!.computeCurrentVelocity(1000, ViewConfiguration.get(context).scaledMaximumFlingVelocity.toFloat())
                        val vx = velocity!!.xVelocity; val vy = velocity!!.yVelocity
                        if (up && hypot(vx, vy) > 150 * density) startFling(if (abs(vx) > abs(vy) / 2) vx else 0f, if (abs(vy) > abs(vx) / 2) vy else 0f) else scroll(x0, y0, 0f, 0f, true)
                    }
                    Mode.PINCH -> if (!win!!.desktop) {
                        frame.scaleX = 1f; frame.scaleY = 1f
                        if (abs(pinch - 1) > 0.05f) {
                            val w = win!!
                            w.zoom *= pinch
                            w.zoom = min(w.zoom, scale / min(density, min(width, height) / 540f))       // no more than had an effect
                            report()
                        }
                    }
                    else -> {}
                }
                mode = Mode.NONE
                velocity?.recycle()
                velocity = null
            }
        }
        return true
    }
    private val coast = object : Runnable {
        override fun run() {
            val more = fling.computeScrollOffset()
            val dx = fling.currX - flingX; val dy = fling.currY - flingY
            flingX = fling.currX; flingY = fling.currY
            if (dx != 0 || dy != 0 || !more) scroll(x0, y0, dx.toFloat(), dy.toFloat(), !more)
            if (more) postOnAnimation(this)
        }
    }
    private fun startFling(vx: Float, vy: Float) {
        flingX = 0; flingY = 0
        fling.fling(0, 0, vx.toInt(), vy.toInt(), -1000000, 1000000, -1000000, 1000000)
        postOnAnimation(coast)
    }
    private fun stopFling(): Boolean {
        if (fling.isFinished) return false
        fling.forceFinished(true)
        removeCallbacks(coast)
        scroll(x0, y0, 0f, 0f, true)
        return true
    }

    private var buttons = 0
    private fun mouse(e: MotionEvent): Boolean {
        when (e.actionMasked) {
            MotionEvent.ACTION_HOVER_MOVE, MotionEvent.ACTION_HOVER_ENTER, MotionEvent.ACTION_MOVE -> move(e.x, e.y)
            MotionEvent.ACTION_SCROLL -> {
                val v = -e.getAxisValue(MotionEvent.AXIS_VSCROLL); val h = e.getAxisValue(MotionEvent.AXIS_HSCROLL)
                spot(e.x, e.y)?.let { on.send('s', Writer().u32(it.id).f32(it.x).f32(it.y).f32(h * 15).f32(v * 15).u16((h * 120).toInt()).u16((v * 120).toInt()).u8(0).u32(on.nextInput())) }
            }
        }
        val now = if (e.actionMasked == MotionEvent.ACTION_CANCEL) 0 else e.buttonState
        for ((bit, b) in listOf(MotionEvent.BUTTON_PRIMARY to 0x110, MotionEvent.BUTTON_SECONDARY to 0x111, MotionEvent.BUTTON_TERTIARY to 0x112, MotionEvent.BUTTON_BACK to 0x113, MotionEvent.BUTTON_FORWARD to 0x114))
            if ((now xor buttons) and bit != 0) button(e.x, e.y, b, now and bit != 0)
        buttons = now
        return true
    }
    override fun onGenericMotionEvent(e: MotionEvent) = if (win != null && e.isFromSource(InputDevice.SOURCE_MOUSE)) mouse(e) else super.onGenericMotionEvent(e)
    override fun onHoverEvent(e: MotionEvent) = if (win != null && e.isFromSource(InputDevice.SOURCE_MOUSE)) mouse(e) else super.onHoverEvent(e)

    // ---------- keyboard ----------

    override fun onCheckIsTextEditor() = win != null
    override fun onCreateInputConnection(a: EditorInfo): InputConnection {
        // No suggestions: what is typed goes straight to the server, where the phone can't see the text around it.
        a.inputType = InputType.TYPE_CLASS_TEXT or InputType.TYPE_TEXT_VARIATION_VISIBLE_PASSWORD or InputType.TYPE_TEXT_FLAG_NO_SUGGESTIONS
        a.imeOptions = EditorInfo.IME_FLAG_NO_EXTRACT_UI or EditorInfo.IME_FLAG_NO_FULLSCREEN or EditorInfo.IME_ACTION_NONE
        return object : BaseInputConnection(this, false) {
            private var composing = ""
            private fun become(t: String) {             // some keyboards compose anyway
                val same = composing.commonPrefixWith(t)
                repeat(composing.codePointCount(same.length, composing.length)) { tap(Keys.BACKSPACE) }
                if (t.length > same.length) on.type(t.substring(same.length))
            }
            override fun setComposingText(t: CharSequence, p: Int): Boolean { become(t.toString()); composing = t.toString(); return true }
            override fun commitText(t: CharSequence, p: Int): Boolean { become(t.toString()); composing = ""; return true }
            override fun finishComposingText(): Boolean { composing = ""; return true }
            override fun deleteSurroundingText(before: Int, after: Int): Boolean { repeat(before) { tap(Keys.BACKSPACE) }; repeat(after) { tap(Keys.DELETE) }; composing = ""; return true }
            override fun performEditorAction(a: Int): Boolean { tap(Keys.ENTER); return true }
        }
    }
    private fun tap(k: Int) { on.key(k, true); on.key(k, false) }

    private companion object { const val DESK_WIDTH = 1280; const val DESK_SCALE = 2f }      // 2560 pixels across

    override fun onKeyDown(code: Int, e: KeyEvent) = hardware(e, true) || super.onKeyDown(code, e)
    override fun onKeyUp(code: Int, e: KeyEvent) = hardware(e, false) || super.onKeyUp(code, e)
    private fun hardware(e: KeyEvent, down: Boolean): Boolean {
        if (win == null || e.isSystem) return false
        val named = when (e.keyCode) {
            KeyEvent.KEYCODE_DEL -> Keys.BACKSPACE; KeyEvent.KEYCODE_ENTER -> Keys.ENTER; KeyEvent.KEYCODE_TAB -> Keys.TAB; KeyEvent.KEYCODE_ESCAPE -> Keys.ESC
            KeyEvent.KEYCODE_FORWARD_DEL -> Keys.DELETE; KeyEvent.KEYCODE_DPAD_UP -> Keys.UP; KeyEvent.KEYCODE_DPAD_DOWN -> Keys.DOWN
            KeyEvent.KEYCODE_DPAD_LEFT -> Keys.LEFT; KeyEvent.KEYCODE_DPAD_RIGHT -> Keys.RIGHT; else -> 0
        }
        val k = if (e.scanCode in 1..247 && e.deviceId > 0) e.scanCode else named       // a real keyboard's codes are Linux's already
        if (k != 0) { if (e.repeatCount == 0) on.key(k, down); return true }
        val u = e.unicodeChar
        if (u == 0) return false
        if (down) on.type(String(Character.toChars(u)))
        return true
    }
}
