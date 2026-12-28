// UDP link to anywin-server, the same as mac/Link.swift: reliable messages, and pictures with loss repair.
// Numbers wrap around, so they are compared by their difference.
package local.anywin

import java.net.InetSocketAddress
import java.nio.ByteBuffer
import java.nio.ByteOrder
import java.nio.channels.DatagramChannel
import java.nio.channels.SelectionKey
import java.nio.channels.Selector
import kotlin.math.max
import kotlin.math.min
import kotlin.random.Random

fun nowMs() = System.nanoTime() / 1e6

class Writer(size: Int = 64) {
    private var b = ByteBuffer.allocate(size).order(ByteOrder.LITTLE_ENDIAN)
    private fun room(n: Int): ByteBuffer {
        if (b.remaining() < n) b = ByteBuffer.allocate((b.position() + n) * 2).order(ByteOrder.LITTLE_ENDIAN).put(b.flip() as ByteBuffer)
        return b
    }
    fun u8(v: Int) = apply { room(1).put(v.toByte()) }
    fun u16(v: Int) = apply { room(2).putShort(v.coerceIn(-32768, 65535).toShort()) }
    fun u32(v: Int) = apply { room(4).putInt(v) }
    fun u64(v: Long) = apply { room(8).putLong(v) }
    fun f32(v: Float) = apply { room(4).putFloat(v) }
    fun raw(d: ByteArray, at: Int = 0, n: Int = d.size) = apply { room(n).put(d, at, n) }
    fun bytes(): ByteArray = b.array().copyOf(b.position())
}

class Reader(val d: ByteArray, private var i: Int = 0, val end: Int = d.size) {
    val left get() = end - i
    val at get() = i
    fun u8() = if (left < 1) { i = end; 0 } else d[i++].toInt() and 255
    fun u16() = u8() or (u8() shl 8)
    fun u32() = u16() or (u16() shl 16)
    fun u64() = (u32().toLong() and 0xffffffffL) or (u32().toLong() shl 32)
    fun rest(): ByteArray = d.copyOfRange(i, end).also { i = end }
    fun take(n: Int): ByteArray { val k = n.coerceIn(0, left); return d.copyOfRange(i, i + k).also { i += k } }
    fun str() = String(take(u32()))
}

class Picture(val win: Int, val type: Int, val key: Boolean, val w: Int, val h: Int, val pw: Int, val ph: Int, val input: Int, val data: ByteArray, val at: Int, val end: Int)

/** Called on the link's thread. */
interface LinkEvents {
    fun up()
    fun down()
    fun unreachable()
    fun takenOver()
    fun message(type: Char, r: Reader)
    fun picture(p: Picture)
    fun sound(r: Reader)
}

class Link(private val address: String, private val port: Int, private val token: Long, private val device: Long, private val on: LinkEvents) {
    private companion object {
        const val HELLO = 0; const val REL = 1; const val ACK = 2; const val NACK = 3; const val PING = 4
        const val FEEDBACK = 5; const val VIDEO = 6; const val BYE = 7; const val AUDIO = 8
        const val FRAG = 1180; const val HEAD = 13; const val VHEAD = 40; const val WINDOW = 1024
    }

    private val lock = Any()
    private var ch: DatagramChannel? = null
    private var sess = 0
    @Volatile private var up = false
    @Volatile private var stopped = false
    private var heard = 0.0
    @Volatile var rtt = 0.0; private set
    @Volatile var bytes = 0L; private set
    @Volatile var repaired = 0; private set
    @Volatile var resent = 0; private set

    fun start() { Thread({ run() }, "link").apply { priority = Thread.MAX_PRIORITY; start() } }
    fun stop() {
        stopped = true
        sender.execute { synchronized(lock) { if (up) put(packet(BYE)) } }
        sender.shutdown()
    }

    private fun packet(kind: Int, size: Int = 64) = Writer(HEAD + size).u64(token).u32(sess).u8(kind)
    private fun put(w: Writer) = put(w.bytes())
    private fun put(d: ByteArray) { try { ch?.write(ByteBuffer.wrap(d)) } catch (_: Exception) {} }

    private fun run() {
        while (!stopped) {
            val ok = try { session() } catch (e: Exception) { android.util.Log.w("anywin", "link: $e"); false }
            if (stopped) break
            if (!ok) { on.unreachable(); Thread.sleep(700) }
        }
        synchronized(lock) { up = false; ch?.close(); ch = null }
    }

    /** One connection, until it is lost. False if the server never answered. */
    private fun session(): Boolean {
        val c = DatagramChannel.open()
        c.setOption(java.net.StandardSocketOptions.SO_RCVBUF, 4 shl 20)
        c.connect(InetSocketAddress(address, port))
        c.configureBlocking(false)
        synchronized(lock) { ch?.close(); ch = c; sess = Random.nextInt(); reset() }
        val sel = Selector.open()
        c.register(sel, SelectionKey.OP_READ)
        val buf = ByteBuffer.allocate(2048).order(ByteOrder.LITTLE_ENDIAN)
        val began = nowMs()
        var asked = 0.0
        sel.use {
            while (!stopped) {
                sel.select(4)
                sel.selectedKeys().clear()
                var budget = 500
                while (budget-- > 0) {
                    buf.clear()
                    if (c.read(buf) <= 0) break
                    if (buf.position() >= HEAD && !got(buf.array(), buf.position())) return true
                }
                val now = nowMs()
                if (!up) {
                    if (now - began > 2500) return false
                    if (now - asked > 300) { asked = now; synchronized(lock) { put(packet(HELLO).u64(device)) } }
                    continue
                }
                if (now - heard > 3500) { synchronized(lock) { up = false }; on.down(); return true }
                tick(now)
            }
        }
        return true
    }

    private fun reset() {
        out.clear(); outNext = 0; outUna = 0; pending.reset()
        inn.clear(); inNext = 0; stream = ByteArray(0); streamLen = 0; ackDue = false
        wins.clear(); missing.clear(); highest = null
        got = 0; lost = 0; delays.clear()
    }

    private fun got(b: ByteArray, n: Int): Boolean {
        val r = Reader(b, 0, n)
        if (r.u64() != token || r.u32() != sess) return true
        val kind = r.u8()
        heard = nowMs()
        when {
            kind == HELLO -> if (!up) { synchronized(lock) { up = true }; on.up() }
            kind == BYE -> { synchronized(lock) { up = false }; stopped = true; on.takenOver(); return false }
            !up -> {}
            kind == REL -> gotRel(r)
            kind == ACK -> synchronized(lock) { gotAck(r) }
            kind == PING -> { val t = nowMs() - Double.fromBits(r.u64()); if (t in 0.0..10000.0) rtt = if (rtt == 0.0) t else rtt * 0.8 + t * 0.2 }
            kind == VIDEO && n > VHEAD -> gotVideo(b, n)
            kind == AUDIO -> on.sound(r)
        }
        return true
    }

    // ---------- reliable messages ----------

    private class Out(val d: ByteArray) { var sends = 0; var at = 0.0; var acked = false }
    private val out = HashMap<Int, Out>()
    private var outNext = 0
    private var outUna = 0
    private val pending = java.io.ByteArrayOutputStream()
    private val inn = HashMap<Int, ByteArray>()
    private var inNext = 0
    private var stream = ByteArray(0)
    private var streamLen = 0
    private var ackDue = false

    // Android allows no network on the main thread, so sending has its own.
    private val sender = java.util.concurrent.Executors.newSingleThreadExecutor { Thread(it, "send").apply { priority = Thread.MAX_PRIORITY; isDaemon = true } }
    fun send(type: Char, body: Writer = Writer(0)) {
        val d = body.bytes()
        if (!stopped) sender.execute {
            synchronized(lock) {
                if (!up) return@synchronized
                pending.write(Writer(5).u32(d.size).u8(type.code).bytes())
                pending.write(d)
                fill()
            }
        }
    }
    private fun fill() {
        if (pending.size() == 0 || outNext - outUna >= WINDOW) return
        val all = pending.toByteArray()
        var off = 0
        while (off < all.size && outNext - outUna < WINDOW) {
            val n = min(FRAG, all.size - off)
            val o = Out(packet(REL, 4 + n).u32(outNext).raw(all, off, n).bytes())
            out[outNext++] = o
            resend(o)
            off += n
        }
        pending.reset()
        pending.write(all, off, all.size - off)
    }
    private fun resend(o: Out) { put(o.d); o.sends++; o.at = nowMs() }
    private fun gotAck(r: Reader) {
        val cum = r.u32()
        val bits = r.u64()
        if (cum - outUna < 0 || cum - outUna > outNext - outUna) return
        while (outUna != cum) out.remove(outUna++)
        val top = if (bits == 0L) -1 else 63 - bits.countLeadingZeroBits()
        val now = nowMs()
        for (k in -1..top) {
            val o = out[cum + 1 + k] ?: continue
            if (k >= 0 && bits ushr k and 1L == 1L) o.acked = true
            else if (k < top && !o.acked && now - o.at > (if (o.sends > 1) rtt else 15.0)) resend(o)
        }
        fill()
    }
    private fun gotRel(r: Reader) {
        val seq = r.u32()
        ackDue = true
        if (seq - inNext !in 0 until WINDOW) return
        if (seq !in inn) inn[seq] = r.rest()
        while (true) {
            val d = inn.remove(inNext) ?: break
            if (streamLen + d.size > stream.size) stream = stream.copyOf((streamLen + d.size) * 2)
            d.copyInto(stream, streamLen)
            streamLen += d.size
            inNext++
        }
        var off = 0
        while (streamLen - off >= 5) {
            val h = Reader(stream, off, streamLen)
            val len = h.u32()
            val type = h.u8().toChar()
            if (len < 0 || streamLen - off - 5 < len) break
            on.message(type, Reader(h.take(len)))
            off += 5 + len
        }
        if (off > 0) { stream.copyInto(stream, 0, off, streamLen); streamLen -= off }
    }

    // ---------- pictures ----------

    private class Asm(val base: Int, val nd: Int, val np: Int, val len: Int) {
        val data = ByteArray(nd * FRAG)
        val have = BooleanArray(nd)
        val parity = HashMap<Int, ByteArray>()
        var count = 0
        var at = 0.0
        var done = false
        /** Rebuild what one lost packet in a group took with it. */
        fun repair(g: Int): Boolean {
            val x = parity[g] ?: return false
            var hole = -1
            for (k in g until nd step np) if (!have[k]) { if (hole >= 0) return false; hole = k }
            if (hole < 0) return false
            val y = x.copyOf()
            for (k in g until nd step np) if (k != hole) { val o = k * FRAG; for (j in 0 until FRAG) y[j] = (y[j].toInt() xor data[o + j].toInt()).toByte() }
            y.copyInto(data, hole * FRAG)
            have[hole] = true
            count++
            return true
        }
    }
    private class Win { var next: Int? = null; val asm = HashMap<Int, Asm>(); var asked = 0.0; var stuck = 0.0 }
    private class Miss(val since: Double) { var asked = 0.0 }
    private val wins = HashMap<Int, Win>()
    private val missing = HashMap<Int, Miss>()
    private var highest: Int? = null
    private var got = 0
    private var lost = 0
    private val delays = ArrayDeque<DoubleArray>()      // when, lowest
    private var queue = 0.0

    private fun gotVideo(b: ByteArray, n: Int) {
        val r = Reader(b, HEAD, n)
        val base = r.u32(); val idx = r.u16(); val nd = r.u16(); val np = r.u16(); val again = r.u8() and 1 == 1
        val win = r.u32(); val frame = r.u32(); val len = r.u32(); val sent = r.u32()
        if (nd == 0 || np == 0 || idx >= nd + np || len > nd * FRAG || len <= (nd - 1) * FRAG) return
        val now = nowMs()
        val v = base + idx
        bytes += n
        if (!again) {
            got++
            val d = now - (sent.toLong() and 0xffffffffL)
            val l = delays.lastOrNull()
            if (l != null && now - l[0] < 1000) l[1] = min(l[1], d) else delays.addLast(doubleArrayOf(now, d))
            if (delays.size > 15) delays.removeFirst()
            queue = max(queue, d - delays.minOf { it[1] })
        }
        missing.remove(v)
        val h = highest
        if (h == null) highest = v
        else if (v - h > 0) {
            if (v - h in 2 until 4000) { for (k in 1 until v - h) missing[h + k] = Miss(now); lost += v - h - 1 }
            highest = v
        }

        val w = wins.getOrPut(win) { Win() }
        w.next?.let { if (frame - it < 0) return }
        val a = w.asm.getOrPut(frame) { Asm(base, nd, np, len) }
        if (a.done || a.nd != nd || a.np != np) return
        a.at = now
        if (idx < nd) {
            if (a.have[idx]) return
            a.have[idx] = true
            a.count++
            b.copyInto(a.data, idx * FRAG, VHEAD, n)
            if (a.count < nd && a.repair(idx % np)) repaired++
        } else if (n - VHEAD == FRAG && a.count < nd) {
            a.parity[idx - nd] = b.copyOfRange(VHEAD, n)
            if (a.repair(idx - nd)) repaired++
        }
        if (a.count < nd) return
        a.done = true
        for (k in 0 until nd + np) missing.remove(base + k)
        if (a.data[1].toInt() == 1) {               // stands on its own: skip whatever is before it
            w.next = frame
            for (f in w.asm.keys.filter { it - frame < 0 }) { val o = w.asm.remove(f)!!; for (k in 0 until o.nd + o.np) missing.remove(o.base + k) }
        }
        while (true) {
            val next = w.next ?: break
            val f = w.asm[next] ?: break
            if (!f.done) break
            w.asm.remove(next)
            w.next = next + 1
            w.stuck = 0.0
            val q = Reader(f.data)
            val type = q.u8(); val key = q.u8() == 1
            val vw = q.u16(); val vh = q.u16(); val pw = q.u16(); val ph = q.u16()
            q.u32()
            val input = q.u32()
            on.picture(Picture(win, type, key, vw, vh, pw, ph, input, f.data, q.at, f.len))
        }
    }

    fun askWhole(win: Int) = send('K', Writer().u32(win))

    // ---------- timers ----------

    private var pinged = 0.0
    private var reported = 0.0

    private fun tick(now: Double) {
        val rtt = if (rtt == 0.0) 200.0 else rtt
        val ask = ArrayList<Int>()
        for ((win, w) in wins) {
            for (a in w.asm.values) if (!a.done && now - a.at > 30)         // its tail never came
                for (k in 0 until a.nd) if (!a.have[k] && a.base + k !in missing) missing[a.base + k] = Miss(now - 20)
            if (w.asm.isNotEmpty()) {
                if (w.stuck == 0.0) w.stuck = now
                if (now - w.stuck > rtt * 3 + 300 && now - w.asked > rtt * 2 + 300) { w.asked = now; askWhole(win) }
            }
        }
        val old = missing.entries.iterator()
        while (old.hasNext()) {
            val (v, m) = old.next()
            if (now - m.since > 1500) old.remove()
            else if (now - m.since > 8 && (m.asked == 0.0 || now - m.asked > rtt * 1.2 + 20)) { m.asked = now; ask.add(v) }
        }
        synchronized(lock) {
            for (c in ask.chunked(250)) { val w = packet(NACK, 1000); c.forEach { w.u32(it) }; put(w) }
            resent += ask.size
            if (ackDue) {
                ackDue = false
                var bits = 0L
                for (s in inn.keys) { val k = s - inNext - 1; if (k in 0..63) bits = bits or (1L shl k) }
                put(packet(ACK).u32(inNext).u64(bits))
            }
            for (o in out.values) if (!o.acked) {
                // Small ones go out twice, 12 ms apart, so a lost key press costs no round trip.
                val wait = if (o.sends == 1 && o.d.size < 300) 12.0 else (rtt * 1.5 + 30) * (if (o.sends > 3) 2 else 1)
                if (now - o.at > wait) resend(o)
            }
            if (now - pinged > 400) { pinged = now; put(packet(PING).u64(now.toRawBits())) }
            if (now - reported > 100) {
                reported = now
                put(packet(FEEDBACK).u16(min(lost, 65535)).u16(min(got, 65535)).u16(min(queue, 65535.0).toInt()).u16(min(rtt, 65535.0).toInt()))
                got = 0; lost = 0; queue = 0.0
            }
        }
    }
}
