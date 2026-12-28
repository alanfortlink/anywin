// The shown window's HEVC, decoded by the phone onto a surface.
package local.anywin

import android.media.MediaCodec
import android.media.MediaFormat
import android.os.Build
import android.os.Handler
import android.os.HandlerThread
import android.util.Log
import android.view.Surface

class Video(private val shown: (Picture) -> Unit, private val broken: (Int) -> Unit) {
    private val thread = HandlerThread("video", android.os.Process.THREAD_PRIORITY_DISPLAY).apply { start() }
    private val h = Handler(thread.looper)
    private var surface: Surface? = null
    private var codec: MediaCodec? = null
    private var size = 0 to 0
    private var win = 0
    private val waiting = ArrayDeque<Picture>()
    private val free = ArrayDeque<Int>()
    private val inside = HashMap<Long, Picture>()
    private var count = 0L
    @Volatile var frames = 0; private set

    /** Where to draw, or null. Returns once the old surface is no longer used. */
    fun target(s: Surface?) {
        val done = java.util.concurrent.CountDownLatch(1)
        h.post { close(); surface = s; done.countDown(); if (s != null && win != 0) broken(win) }
        if (s == null) done.await(500, java.util.concurrent.TimeUnit.MILLISECONDS)
    }
    fun show(id: Int) = h.post { if (win != id) { close(); win = id } }
    fun decode(p: Picture) = h.post { take(p) }

    private fun take(p: Picture) {
        if (p.win != win || p.type != 2) return
        val s = surface ?: return
        if (p.key) {
            val sets = p.data.copyOfRange(p.at, firstSlice(p))
            if (codec == null || size != p.pw to p.ph) open(s, p, sets)          // other changes it takes as they come
        }
        if (codec == null) { broken(win); return }
        waiting.addLast(p)
        feed()
    }

    /** Everything before the first slice is parameter sets. */
    private fun firstSlice(p: Picture): Int {
        val d = p.data
        var i = p.at
        while (i + 3 < p.end) {
            if (d[i].toInt() == 0 && d[i + 1].toInt() == 0 && d[i + 2].toInt() == 1) {
                if ((d[i + 3].toInt() shr 1 and 63) < 32) return if (i > p.at && d[i - 1].toInt() == 0) i - 1 else i
                i += 3
            } else i++
        }
        return p.at
    }

    private fun open(s: Surface, p: Picture, sets: ByteArray) {
        close()
        try {
            val f = MediaFormat.createVideoFormat(MediaFormat.MIMETYPE_VIDEO_HEVC, p.pw, p.ph)
            if (sets.isNotEmpty()) f.setByteBuffer("csd-0", java.nio.ByteBuffer.wrap(sets))
            f.setInteger(MediaFormat.KEY_MAX_INPUT_SIZE, 4 shl 20)
            f.setInteger(MediaFormat.KEY_PRIORITY, 0)
            if (Build.VERSION.SDK_INT >= 30) f.setInteger(MediaFormat.KEY_LOW_LATENCY, 1)
            val c = MediaCodec.createDecoderByType(MediaFormat.MIMETYPE_VIDEO_HEVC)
            codec = c
            c.setCallback(object : MediaCodec.Callback() {
                override fun onInputBufferAvailable(m: MediaCodec, i: Int) { if (m === codec) { free.addLast(i); feed() } }
                override fun onOutputBufferAvailable(m: MediaCodec, i: Int, info: MediaCodec.BufferInfo) {
                    if (m !== codec) return
                    m.releaseOutputBuffer(i, true)
                    frames++
                    inside.remove(info.presentationTimeUs)?.let(shown)
                    inside.keys.removeAll { it < info.presentationTimeUs }
                }
                override fun onError(m: MediaCodec, e: MediaCodec.CodecException) { Log.w("anywin", "decoder: $e"); if (m === codec) { close(); broken(win) } }
                override fun onOutputFormatChanged(m: MediaCodec, f: MediaFormat) {}
            }, h)
            c.configure(f, s, null, 0)
            c.start()
            size = p.pw to p.ph
            Log.i("anywin", "decoder: ${c.name} ${p.pw}x${p.ph}")
        } catch (e: Exception) {
            Log.w("anywin", "can't decode: $e")
            close()
        }
    }

    private fun feed() {
        val c = codec ?: return
        try {
            while (waiting.isNotEmpty() && free.isNotEmpty()) {
                val p = waiting.removeFirst()
                val i = free.removeFirst()
                val b = c.getInputBuffer(i)!!
                b.clear()
                b.put(p.data, p.at, p.end - p.at)
                val t = ++count * 1000
                inside[t] = p
                c.queueInputBuffer(i, 0, p.end - p.at, t, if (p.key) MediaCodec.BUFFER_FLAG_KEY_FRAME else 0)
            }
        } catch (e: Exception) { Log.w("anywin", "decoder: $e"); close(); broken(win) }
    }

    private fun close() {
        val c = codec
        codec = null
        waiting.clear(); free.clear(); inside.clear()
        try { c?.release() } catch (_: Exception) {}
    }
}
