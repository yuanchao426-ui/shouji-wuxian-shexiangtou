package com.wicam.app

import android.annotation.SuppressLint
import android.content.Context
import android.graphics.SurfaceTexture
import android.hardware.camera2.*
import android.media.MediaCodec
import android.media.MediaCodecInfo
import android.media.MediaFormat
import android.os.Handler
import android.os.HandlerThread
import android.util.Log
import android.util.Range
import android.util.Size
import android.view.Surface
import android.view.TextureView
import java.util.concurrent.atomic.AtomicBoolean

class CameraStreamer(
    private val context: Context,
    private val previewView: TextureView,
    private val onEncodedFrame: (data: ByteArray, isKeyFrame: Boolean, isPortrait: Boolean, timestampUs: Long) -> Unit
) {
    companion object {
        private const val TAG = "WiCamCamera"
        private const val MIME_AVC = MediaFormat.MIMETYPE_VIDEO_AVC
        private const val FPS = 30
        private const val BITRATE = 6_000_000 // 6 Mbps for crisp 1080P@30
        private const val I_FRAME_INTERVAL = 1
    }

    @Volatile var useFrontCamera: Boolean = false
    @Volatile var isPortraitMode: Boolean = true // Default 9:16 (1080x1920)
    @Volatile var rotationDegrees: Int = 0
    @Volatile var mirrorHorizontal: Boolean = false

    private val running = AtomicBoolean(false)
    private var bgThread: HandlerThread? = null
    private var bgHandler: Handler? = null
    private var encoderThread: Thread? = null

    private var cameraDevice: CameraDevice? = null
    private var captureSession: CameraCaptureSession? = null
    private var encoder: MediaCodec? = null
    private var encoderSurface: Surface? = null
    private var previewSurface: Surface? = null
    private var csdConfig: ByteArray? = null

    private fun encWidth(): Int = if (isPortraitMode) 1080 else 1920
    private fun encHeight(): Int = if (isPortraitMode) 1920 else 1080

    fun start() {
        if (running.getAndSet(true)) return
        bgThread = HandlerThread("WiCam-CamBg").apply { start() }
        bgHandler = Handler(bgThread!!.looper)
        openPipeline()
    }

    fun restart() {
        if (!running.get()) return
        closePipeline()
        openPipeline()
    }

    fun stop() {
        running.set(false)
        closePipeline()
        bgThread?.quitSafely()
        try { bgThread?.join(800) } catch (_: Exception) {}
        bgThread = null
        bgHandler = null
    }

    @SuppressLint("MissingPermission")
    private fun openPipeline() {
        try {
            val w = encWidth()
            val h = encHeight()
            setupEncoder(w, h)

            val manager = context.getSystemService(Context.CAMERA_SERVICE) as CameraManager
            val cameraId = selectCameraId(manager) ?: run {
                Log.e(TAG, "No suitable camera found")
                return
            }

            // Pick a matching 16:9 camera stream size (sensors are natively landscape 1920x1080)
            val chars = manager.getCameraCharacteristics(cameraId)
            val map = chars.get(CameraCharacteristics.SCALER_STREAM_CONFIGURATION_MAP)
            val targetSize = pickBestSize(
                map?.getOutputSizes(SurfaceTexture::class.java),
                1920, 1080
            )

            if (previewView.isAvailable) {
                previewView.surfaceTexture?.setDefaultBufferSize(targetSize.width, targetSize.height)
                previewSurface = Surface(previewView.surfaceTexture)
            }

            manager.openCamera(cameraId, object : CameraDevice.StateCallback() {
                override fun onOpened(camera: CameraDevice) {
                    cameraDevice = camera
                    createCaptureSession(camera, targetSize)
                }

                override fun onDisconnected(camera: CameraDevice) {
                    camera.close()
                    cameraDevice = null
                }

                override fun onError(camera: CameraDevice, error: Int) {
                    Log.e(TAG, "Camera error: $error")
                    camera.close()
                    cameraDevice = null
                }
            }, bgHandler)
        } catch (e: Exception) {
            Log.e(TAG, "openPipeline error", e)
        }
    }

    private fun setupEncoder(width: Int, height: Int) {
        csdConfig = null
        val format = MediaFormat.createVideoFormat(MIME_AVC, width, height).apply {
            setInteger(
                MediaFormat.KEY_COLOR_FORMAT,
                MediaCodecInfo.CodecCapabilities.COLOR_FormatSurface
            )
            setInteger(MediaFormat.KEY_BIT_RATE, BITRATE)
            setInteger(MediaFormat.KEY_FRAME_RATE, FPS)
            setInteger(MediaFormat.KEY_I_FRAME_INTERVAL, I_FRAME_INTERVAL)
            setInteger(
                MediaFormat.KEY_BITRATE_MODE,
                MediaCodecInfo.EncoderCapabilities.BITRATE_MODE_CBR
            )
        }

        val codec = MediaCodec.createEncoderByType(MIME_AVC)
        codec.configure(format, null, null, MediaCodec.CONFIGURE_FLAG_ENCODE)
        val inputSurface = codec.createInputSurface()
        codec.start()

        encoder = codec
        encoderSurface = inputSurface

        encoderThread = Thread({
            drainEncoder(codec)
        }, "WiCam-H264Drain").apply {
            priority = Thread.MAX_PRIORITY - 1
            start()
        }
    }

    private fun drainEncoder(codec: MediaCodec) {
        val info = MediaCodec.BufferInfo()
        while (running.get() && encoder === codec) {
            try {
                val outIndex = codec.dequeueOutputBuffer(info, 20_000)
                if (outIndex >= 0) {
                    val outBuf = codec.getOutputBuffer(outIndex)
                    if (outBuf != null && info.size > 0) {
                        outBuf.position(info.offset)
                        outBuf.limit(info.offset + info.size)
                        val chunk = ByteArray(info.size)
                        outBuf.get(chunk)

                        val isConfig = (info.flags and MediaCodec.BUFFER_FLAG_CODEC_CONFIG) != 0
                        val isKey = (info.flags and MediaCodec.BUFFER_FLAG_KEY_FRAME) != 0

                        if (isConfig) {
                            csdConfig = chunk
                        } else if (isKey && csdConfig != null) {
                            // Prepend SPS/PPS before every IDR frame so late joiners decode immediately
                            val combined = ByteArray(csdConfig!!.size + chunk.size)
                            System.arraycopy(csdConfig!!, 0, combined, 0, csdConfig!!.size)
                            System.arraycopy(chunk, 0, combined, csdConfig!!.size, chunk.size)
                            onEncodedFrame(combined, true, isPortraitMode, info.presentationTimeUs)
                        } else {
                            onEncodedFrame(chunk, isKey, isPortraitMode, info.presentationTimeUs)
                        }
                    }
                    codec.releaseOutputBuffer(outIndex, false)
                }
            } catch (e: Exception) {
                if (running.get()) {
                    Log.w(TAG, "drainEncoder exception: ${e.message}")
                }
                break
            }
        }
    }

    private fun createCaptureSession(camera: CameraDevice, size: Size) {
        val targets = mutableListOf<Surface>()
        encoderSurface?.let { targets.add(it) }
        previewSurface?.let { if (it.isValid) targets.add(it) }
        if (targets.isEmpty()) return

        @Suppress("DEPRECATION")
        camera.createCaptureSession(targets, object : CameraCaptureSession.StateCallback() {
            override fun onConfigured(session: CameraCaptureSession) {
                if (cameraDevice == null) return
                captureSession = session
                try {
                    val req = camera.createCaptureRequest(CameraDevice.TEMPLATE_RECORD).apply {
                        targets.forEach { addTarget(it) }
                        set(CaptureRequest.CONTROL_MODE, CaptureRequest.CONTROL_MODE_AUTO)
                        set(
                            CaptureRequest.CONTROL_AF_MODE,
                            CaptureRequest.CONTROL_AF_MODE_CONTINUOUS_VIDEO
                        )
                        set(
                            CaptureRequest.CONTROL_AE_TARGET_FPS_RANGE,
                            Range(FPS, FPS)
                        )
                    }
                    session.setRepeatingRequest(req.build(), null, bgHandler)
                } catch (e: Exception) {
                    Log.e(TAG, "setRepeatingRequest failed", e)
                }
            }

            override fun onConfigureFailed(session: CameraCaptureSession) {
                Log.e(TAG, "CaptureSession configure failed")
            }
        }, bgHandler)
    }

    private fun selectCameraId(manager: CameraManager): String? {
        val wantFacing = if (useFrontCamera) {
            CameraCharacteristics.LENS_FACING_FRONT
        } else {
            CameraCharacteristics.LENS_FACING_BACK
        }
        for (id in manager.cameraIdList) {
            val c = manager.getCameraCharacteristics(id)
            if (c.get(CameraCharacteristics.LENS_FACING) == wantFacing) return id
        }
        return manager.cameraIdList.firstOrNull()
    }

    private fun pickBestSize(sizes: Array<Size>?, wantW: Int, wantH: Int): Size {
        if (sizes.isNullOrEmpty()) return Size(wantW, wantH)
        return sizes.firstOrNull { it.width == wantW && it.height == wantH }
            ?: sizes.minByOrNull { kotlin.math.abs(it.width - wantW) + kotlin.math.abs(it.height - wantH) }
            ?: Size(wantW, wantH)
    }

    private fun closePipeline() {
        try { captureSession?.close() } catch (_: Exception) {}
        captureSession = null
        try { cameraDevice?.close() } catch (_: Exception) {}
        cameraDevice = null
        val oldEncoder = encoder
        encoder = null
        try { encoderThread?.join(500) } catch (_: Exception) {}
        encoderThread = null
        try { oldEncoder?.stop() } catch (_: Exception) {}
        try { oldEncoder?.release() } catch (_: Exception) {}
        try { encoderSurface?.release() } catch (_: Exception) {}
        encoderSurface = null
        try { previewSurface?.release() } catch (_: Exception) {}
        previewSurface = null
    }
}
