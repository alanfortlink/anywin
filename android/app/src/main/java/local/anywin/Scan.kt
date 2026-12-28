// Reads the Mac's QR code with the phone's camera. Nothing to download, nothing leaves the phone.
package local.anywin

import android.Manifest
import android.annotation.SuppressLint
import android.app.Activity
import android.content.Intent
import android.content.pm.PackageManager
import android.graphics.ImageFormat
import android.graphics.SurfaceTexture
import android.hardware.camera2.CameraCaptureSession
import android.hardware.camera2.CameraCharacteristics
import android.hardware.camera2.CameraDevice
import android.hardware.camera2.CameraManager
import android.hardware.camera2.CaptureRequest
import android.media.ImageReader
import android.os.Bundle
import android.os.Handler
import android.os.HandlerThread
import android.util.Log
import android.util.Size
import android.view.Gravity
import android.view.Surface
import android.view.TextureView
import android.widget.FrameLayout
import android.widget.TextView
import com.google.zxing.BinaryBitmap
import com.google.zxing.DecodeHintType
import com.google.zxing.PlanarYUVLuminanceSource
import com.google.zxing.ReaderException
import com.google.zxing.common.HybridBinarizer
import com.google.zxing.qrcode.QRCodeReader

class Scan : Activity() {
    private val thread = HandlerThread("camera").apply { start() }
    private val h = Handler(thread.looper)
    private lateinit var view: TextureView
    private lateinit var root: FrameLayout
    private var camera: CameraDevice? = null
    private var images: ImageReader? = null
    private var opening = false
    private var done = false

    override fun onCreate(b: Bundle?) {
        super.onCreate(b)
        view = TextureView(this)
        root = FrameLayout(this).apply { setBackgroundColor(0xFF000000.toInt()); clipChildren = true; addView(view, FrameLayout.LayoutParams(1, 1, Gravity.CENTER)) }
        val d = resources.displayMetrics.density
        root.addView(TextView(this).apply {
            text = "Point at the code on your Mac"; textSize = 16f; setTextColor(-1); gravity = Gravity.CENTER
            setBackgroundColor(0x99000000.toInt()); setPadding((16 * d).toInt(), (14 * d).toInt(), (16 * d).toInt(), (40 * d).toInt())
        }, FrameLayout.LayoutParams(-1, -2, Gravity.BOTTOM))
        setContentView(root)
        view.surfaceTextureListener = object : TextureView.SurfaceTextureListener {
            override fun onSurfaceTextureAvailable(t: SurfaceTexture, w: Int, h: Int) = start()
            override fun onSurfaceTextureSizeChanged(t: SurfaceTexture, w: Int, h: Int) {}
            override fun onSurfaceTextureDestroyed(t: SurfaceTexture) = true
            override fun onSurfaceTextureUpdated(t: SurfaceTexture) {}
        }
        if (checkSelfPermission(Manifest.permission.CAMERA) != PackageManager.PERMISSION_GRANTED) requestPermissions(arrayOf(Manifest.permission.CAMERA), 1)
    }
    override fun onRequestPermissionsResult(n: Int, p: Array<String>, r: IntArray) {
        if (r.firstOrNull() == PackageManager.PERMISSION_GRANTED) start()
        else if (r.isNotEmpty()) end(null, "Without the camera, paste the code instead")
    }
    override fun onResume() { super.onResume(); start() }
    override fun onPause() { super.onPause(); stop() }
    override fun onDestroy() { super.onDestroy(); stop(); thread.quitSafely() }

    private fun end(code: String?, why: String? = null) {
        if (done) return
        done = true
        setResult(if (code != null) RESULT_OK else RESULT_CANCELED, Intent().putExtra("code", code).putExtra("why", why))
        finish()
    }
    private fun failed(e: Any) { Log.w("anywin", "camera: $e"); runOnUiThread { end(null, "The camera doesn't work here. Paste the code instead.") } }

    @SuppressLint("MissingPermission")
    private fun start() {
        val t = view.surfaceTexture ?: return
        if (camera != null || opening || done || isFinishing || checkSelfPermission(Manifest.permission.CAMERA) != PackageManager.PERMISSION_GRANTED) return
        try {
            val m = getSystemService(CameraManager::class.java)
            val id = m.cameraIdList.firstOrNull { m.getCameraCharacteristics(it)[CameraCharacteristics.LENS_FACING] == CameraCharacteristics.LENS_FACING_BACK } ?: m.cameraIdList.firstOrNull() ?: return failed("none")
            val about = m.getCameraCharacteristics(id)
            val sizes = about[CameraCharacteristics.SCALER_STREAM_CONFIGURATION_MAP]!!.getOutputSizes(ImageFormat.YUV_420_888)
            val s = sizes.filter { it.width <= 1920 && it.height <= 1080 }.maxByOrNull { it.width * it.height } ?: Size(640, 480)
            t.setDefaultBufferSize(s.width, s.height)
            // The picture comes on its side; fill the screen with it.
            val k = maxOf(root.width / s.height.toFloat(), root.height / s.width.toFloat())
            view.layoutParams = FrameLayout.LayoutParams((s.height * k).toInt(), (s.width * k).toInt(), Gravity.CENTER)
            val show = Surface(t)
            val read = ImageReader.newInstance(s.width, s.height, ImageFormat.YUV_420_888, 2)
            read.setOnImageAvailableListener({ look(it) }, h)
            images = read
            opening = true
            m.openCamera(id, object : CameraDevice.StateCallback() {
                override fun onOpened(c: CameraDevice) {
                    runOnUiThread { opening = false; if (images !== read) c.close() else { camera = c; preview(c, show, read, about) } }
                }
                override fun onDisconnected(c: CameraDevice) { c.close(); runOnUiThread { opening = false; if (camera === c) camera = null } }
                override fun onError(c: CameraDevice, e: Int) { c.close(); failed(e) }
            }, h)
        } catch (e: Exception) { opening = false; failed(e) }
    }
    @Suppress("DEPRECATION")
    private fun preview(c: CameraDevice, show: Surface, read: ImageReader, about: CameraCharacteristics) {
        try {
            c.createCaptureSession(listOf(show, read.surface), object : CameraCaptureSession.StateCallback() {
                override fun onConfigured(s: CameraCaptureSession) {
                    try {
                        val r = c.createCaptureRequest(CameraDevice.TEMPLATE_PREVIEW)
                        r.addTarget(show); r.addTarget(read.surface)
                        if (about[CameraCharacteristics.CONTROL_AF_AVAILABLE_MODES]?.contains(CaptureRequest.CONTROL_AF_MODE_CONTINUOUS_PICTURE) == true)
                            r.set(CaptureRequest.CONTROL_AF_MODE, CaptureRequest.CONTROL_AF_MODE_CONTINUOUS_PICTURE)
                        s.setRepeatingRequest(r.build(), null, h)
                    } catch (e: Exception) { Log.w("anywin", "camera closed: $e") }        // left meanwhile
                }
                override fun onConfigureFailed(s: CameraCaptureSession) = failed("not configured")
            }, h)
        } catch (e: Exception) { failed(e) }
    }
    private fun stop() {
        camera?.close(); camera = null
        images?.let { i -> h.post { i.close() } }; images = null
    }

    private val reader = QRCodeReader()
    private fun look(r: ImageReader) {
        try {
            r.acquireLatestImage()?.use { i ->
                val p = i.planes[0]
                val d = ByteArray(p.rowStride * i.height)
                p.buffer.get(d, 0, minOf(d.size, p.buffer.remaining()))
                val code = reader.decode(BinaryBitmap(HybridBinarizer(PlanarYUVLuminanceSource(d, p.rowStride, i.height, 0, 0, i.width, i.height, false))), mapOf(DecodeHintType.TRY_HARDER to true)).text
                if (code.startsWith("anywin://pair/")) runOnUiThread { end(code) }
            }
        } catch (_: ReaderException) { } catch (e: IllegalStateException) { Log.w("anywin", "camera: $e") }
        reader.reset()
    }
}
