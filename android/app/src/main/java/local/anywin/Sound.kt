// Plays the sound of the server's apps, with just enough buffer for the network. Works like mac/Sound.swift.
package local.anywin

import android.media.AudioAttributes
import android.media.AudioFormat
import android.media.AudioTimestamp
import android.media.AudioTrack
import android.media.MediaCodec
import android.media.MediaFormat
import android.util.Log
import java.nio.ByteBuffer
import java.nio.ByteOrder
import java.util.concurrent.LinkedBlockingQueue
import java.util.concurrent.TimeUnit
import kotlin.math.max
import kotlin.math.min
import kotlin.math.sqrt

class Sound {
    private companion object { const val FRAME = 480; const val LEAST = 1920; const val MOST = 9600; const val SIZE = 1 shl 15 }
    private class Packet(val seq: Int, val d: ByteArray?)       // null: a new connection

    private val packets = LinkedBlockingQueue<Packet>()
    private val lock = Object()
    private val ring = ShortArray(SIZE * 2)
    private var head = 0
    private var count = 0
    private var want = 7200
    private var level = 0.0
    private var playing = false
    private var ranDry = false
    private var noted = false
    private var ramp = 0
    private var low = Int.MAX_VALUE
    private var watched = 0
    private var old = 0
    private var fade = 0
    private var excess = 0
    private var lastPush = 0.0
    private var driedAt = 0.0
    private var output = 0.0
    private var ended = false
    var gaps = 0; private set
    var missed = 0; private set

    init {
        Thread({ decode() }, "opus").apply { priority = Thread.MAX_PRIORITY; start() }
        Thread({ play() }, "sound").apply { priority = Thread.MAX_PRIORITY; start() }
    }
    fun end() { synchronized(lock) { ended = true; lock.notifyAll() } }

    fun reset() { packets.add(Packet(0, null)) }
    fun got(r: Reader) {
        val newest = r.u32()
        val n = r.u8()
        val l = ArrayList<Packet>(3)
        for (k in 0 until n) { val len = r.u16(); if (len == 0 || len > r.left) break; l.add(Packet(newest - k, r.take(len))) }
        l.reversed().forEach { packets.add(it) }
    }

    /** How far the sound is behind its arrival, in ms; 0 when nothing plays. */
    val delay: Double get() = synchronized(lock) { if (nowMs() - lastPush < 1000) level / 48 + output else 0.0 }
    val text: String get() = synchronized(lock) { "sound " + (if (playing) "%.0f+%.0f ms".format(level / 48, output) else "off") + "  gaps $gaps  missed $missed" }

    // ---------- decoding ----------

    private fun open(): MediaCodec? = try {
        val f = MediaFormat.createAudioFormat(MediaFormat.MIMETYPE_AUDIO_OPUS, 48000, 2)
        val id = ByteBuffer.allocate(19).order(ByteOrder.LITTLE_ENDIAN).put("OpusHead".toByteArray()).put(1).put(2).putShort(0).putInt(48000).putShort(0).put(0)
        id.flip()
        f.setByteBuffer("csd-0", id)
        for (k in 1..2) f.setByteBuffer("csd-$k", ByteBuffer.allocate(8).order(ByteOrder.nativeOrder()).putLong(0).apply { flip() })
        MediaCodec.createDecoderByType(MediaFormat.MIMETYPE_AUDIO_OPUS).apply { configure(f, null, null, 0); start() }
    } catch (e: Exception) { Log.w("anywin", "no sound: $e"); null }

    private fun decode() {
        val c = open() ?: return
        val info = MediaCodec.BufferInfo()
        var next: Int? = null
        var joined = false
        var t = 0L
        val frame = ShortArray(FRAME * 2)
        var have = 0
        fun drain(wait: Long) {
            while (true) {
                val o = c.dequeueOutputBuffer(info, wait)
                if (o == MediaCodec.INFO_OUTPUT_FORMAT_CHANGED) continue
                if (o < 0) return
                val b = c.getOutputBuffer(o)!!.order(ByteOrder.nativeOrder())
                b.position(info.offset).limit(info.offset + info.size)
                val s = b.asShortBuffer()
                while (s.hasRemaining()) {
                    val n = min(s.remaining(), frame.size - have)
                    s.get(frame, have, n)
                    have += n
                    if (have == frame.size) { have = 0; push(frame, joined) }
                }
                c.releaseOutputBuffer(o, false)
            }
        }
        try {
            while (!ended) {
                val p = packets.poll(if (next == null) 200 else 4, TimeUnit.MILLISECONDS)
                if (p == null) { drain(0); continue }
                if (p.d == null) { next = null; continue }
                val gap = next?.let { p.seq - it }
                if (gap != null && gap < 0 && gap > -500) continue              // had it already
                joined = gap != null && gap in 0 until 20
                if (joined && gap!! > 0) {                                       // lost for good
                    synchronized(lock) { missed += gap }
                    repeat(gap) { push(ShortArray(FRAME * 2), true) }
                }
                next = p.seq + 1
                var i = c.dequeueInputBuffer(20000)
                if (i < 0) { drain(5000); i = c.dequeueInputBuffer(20000) }
                if (i < 0) continue
                c.getInputBuffer(i)!!.apply { clear(); put(p.d) }
                c.queueInputBuffer(i, 0, p.d.size, t, 0)
                t += 10000
                drain(2000)
            }
        } catch (e: Exception) { Log.w("anywin", "sound: $e") }
        c.release()
    }

    private fun push(s: ShortArray, joined: Boolean) = synchronized(lock) {
        val now = nowMs()
        if (ranDry && !noted) {
            noted = true
            if (!joined) ranDry = false
            else { gaps++; want = min(max(want, ((now - driedAt) * 48).toInt() + LEAST), MOST) }        // the network paused
        }
        if (count > 28000) { head += count - MOST; count = MOST; fade = 0; ramp = 0 }
        else if (count > 14400) excess = count - MOST
        for (i in 0 until FRAME) {
            val at = (head + count + i and SIZE - 1) * 2
            ring[at] = s[i * 2]
            ring[at + 1] = s[i * 2 + 1]
        }
        count += FRAME
        lastPush = now
        lock.notifyAll()
    }

    // ---------- playing ----------

    private fun play() {
        val least = AudioTrack.getMinBufferSize(48000, AudioFormat.CHANNEL_OUT_STEREO, AudioFormat.ENCODING_PCM_16BIT)
        val track = AudioTrack.Builder()
            .setAudioAttributes(AudioAttributes.Builder().setUsage(AudioAttributes.USAGE_MEDIA).setContentType(AudioAttributes.CONTENT_TYPE_MOVIE).build())
            .setAudioFormat(AudioFormat.Builder().setSampleRate(48000).setChannelMask(AudioFormat.CHANNEL_OUT_STEREO).setEncoding(AudioFormat.ENCODING_PCM_16BIT).build())
            .setPerformanceMode(AudioTrack.PERFORMANCE_MODE_LOW_LATENCY).setBufferSizeInBytes(max(least, 1)).build()
        val s = ShortArray(FRAME * 2)
        val ts = AudioTimestamp()
        var written = 0L
        var looked = 0.0
        while (true) {
            synchronized(lock) {
                if (!ended && nowMs() - lastPush > 5000) {
                    track.pause()
                    while (!ended && nowMs() - lastPush > 5000) lock.wait()
                }
                if (ended) { track.release(); return }
                render(s)
            }
            if (track.playState != AudioTrack.PLAYSTATE_PLAYING) track.play()
            if (track.write(s, 0, s.size) < 0) Thread.sleep(10)
            written += FRAME
            if (nowMs() - looked > 1000 && track.getTimestamp(ts)) {            // Bluetooth has a lot of delay
                looked = nowMs()
                val behind = (written - ts.framePosition) / 48.0 - (System.nanoTime() - ts.nanoTime) / 1e6
                if (behind in 0.0..1000.0) synchronized(lock) { output = behind }
            }
        }
    }

    private fun render(out: ShortArray) {
        if (!playing && count >= max(if (ranDry) 2880 else want, FRAME)) {
            playing = true; ranDry = false; noted = false; ramp = 0; fade = 0; low = Int.MAX_VALUE; watched = 0; level = count.toDouble()
        }
        if (playing && excess > 0) { skip(); excess = 0 }
        for (i in 0 until FRAME) {
            if (playing && count > 0) {
                val at = (head and SIZE - 1) * 2
                val g = min(1f, ramp / 96f)
                var x = ring[at].toFloat()
                var y = ring[at + 1].toFloat()
                if (fade > 0) {
                    val o = (old and SIZE - 1) * 2
                    val f = fade / FRAME.toFloat()
                    x += (ring[o] - x) * f
                    y += (ring[o + 1] - y) * f
                    old++; fade--
                }
                lastL = x * g; lastR = y * g
                head++; count--; ramp++
            } else {
                if (playing) { playing = false; ranDry = true; driedAt = nowMs() }
                lastL *= 0.985f; lastR *= 0.985f            // no click
            }
            out[i * 2] = lastL.toInt().toShort()
            out[i * 2 + 1] = lastR.toInt().toShort()
        }
        if (!playing) return
        level += (count - level) * 0.01
        low = min(low, count)
        watched += FRAME
        if (watched > 30 * 48000) {                         // a delay nothing needed for half a minute
            if (low > 2400) { excess = low - 1440; want = max(LEAST, want - excess) }
            low = Int.MAX_VALUE
            watched = 0
        }
    }
    private var lastL = 0f
    private var lastR = 0f

    /** Jump ahead by about `excess`, to where the sound looks the same, and blend over. */
    private fun skip() {
        if (fade > 0 || count <= excess + FRAME * 2) return
        var best = excess
        var most = Float.NEGATIVE_INFINITY
        for (d in max(1, excess - 240)..excess + 240 step 4) {
            var sum = 0f
            var power = 1f
            for (i in 0 until FRAME step 4) {
                val a = ring[(head + i and SIZE - 1) * 2].toFloat()
                val b = ring[(head + d + i and SIZE - 1) * 2].toFloat()
                sum += a * b; power += b * b
            }
            val score = sum / sqrt(power)
            if (score > most) { most = score; best = d }
        }
        old = head; fade = FRAME
        head += best; count -= best
    }
}
