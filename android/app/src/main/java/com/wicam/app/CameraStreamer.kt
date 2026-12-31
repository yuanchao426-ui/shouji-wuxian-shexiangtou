package com.wicam.app

import android.annotation.SuppressLint
import android.content.Context
import android.graphics.Matrix
import android.graphics.RectF
import android.graphics.SurfaceTexture
import android.hardware.camera2.*
import android.media.MediaCodec
import android.media.MediaCodecInfo
import android.media.MediaFormat
import android.media.MediaRecorder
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
    private val onEncodedFrame: (data: ByteArray, isKeyFrame: Boolean, isPortrait: Boolean, timestampUs: Long) -> Unit,
    private val onStateMessage: (message: String, isError: Boolean) -> Unit
) {
    companion object {
        private const val TAG = "WiCamCamera"
        private const val MIME_AVC = MediaFormat.MIMETYPE_VIDEO_AVC
        private const val FPS = 30
        private const val BITRATE = 4_000_000 // 4 Mbps: crisp 1080P@30 with lower Wi-Fi jitter
        private const val I_FRAME_INTERVAL = 1
    }

    @Volatile var useFrontCamera: Boolean = false
    @Volatile var isPortraitMode: Boolean = true // Default 9:16
    @Volatile var rotationDegrees: Int = 0
    @Volatile var mirrorHorizontal: Boolean = false
    @Volatile var sensorOrientation: Int = 90
        private set
    @Volatile var streamWidth: Int = 1920
        private set
    @Volatile var streamHeight: Int = 1080
        private set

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

    fun updatePreviewTransform() {
        previewView.post {
            val viewW = previewView.width.toFloat()
            val viewH = previewView.height.toFloat()
            if (viewW <= 0f || viewH <= 0f) return@post

            val bufW = streamWidth.toFloat()
            val bufH = streamHeight.toFloat()
            val matrix = Matrix()
            val centerX = viewW / 2f
            val centerY = viewH / 2f

            // Rotate the landscape sensor buffer to upright portrait display on the phone
            val previewRot = sensorOrientation.toFloat()
            val swapped = (sensorOrientation == 90 || sensorOrientation == 270)
            val contentW = if (swapped) bufH else bufW
            val contentH = if (swapped) bufW else bufH

            // Center-crop scale so preview fills screen cleanly without stretching
            val scale = maxOf(viewW / contentW, viewH / contentH)
            val srcRect = RectF(0f, 0f, bufW, bufH)
            val dstRect = RectF(
                centerX - bufW / 2f,
                centerY - bufH / 2f,
                centerX + bufW / 2f,
                centerY + bufH / 2f
            )
            matrix.setRectToRect(srcRect, dstRect, Matrix.ScaleToFit.FILL)

            // Adjust scale after rotation for TextureView default mapping
            val sx = (contentW * scale) / viewW
            val sy = (contentH * scale) / viewH
            matrix.reset()
            matrix.postRotate(previewRot, centerX, centerY)
            if (useFrontCamera != mirrorHorizontal) {
                matrix.postScale(-1f, 1f, centerX, centerY)
            }
            if (swapped) {
                matrix.postScale(sy, sx, centerX, centerY)
            } else {
                matrix.postScale(sx, sy, centerX, centerY)
            }
            previewView.setTransform(matrix)
        }
    }

    @SuppressLint("MissingPermission")
    private fun openPipeline() {
        try {
            val manager = context.getSystemService(Context.CAMERA_SERVICE) as CameraManager
            val cameraId = selectCameraId(manager) ?: run {
                onStateMessage("未找到可用摄像头", true)
                return
            }

            val chars = manager.getCameraCharacteristics(cameraId)
            sensorOrientation = chars.get(CameraCharacteristics.SENSOR_ORIENTATION) ?: 90
            val map = chars.get(CameraCharacteristics.SCALER_STREAM_CONFIGURATION_MAP)

            // Always pick a landscape size natively supported by BOTH Camera2 preview and MediaCodec/MediaRecorder
            val previewSizes = map?.getOutputSizes(SurfaceTexture::class.java)
            val codecSizes = map?.getOutputSizes(MediaRecorder::class.java)
            val targetSize = pickCompatibleSize(previewSizes, codecSizes)
            streamWidth = targetSize.width
            streamHeight = targetSize.height

            Log.i(TAG, "Opening camera $cameraId (${streamWidth}x${streamHeight}, sensorOrient=$sensorOrientation)")
            onStateMessage("正在启动摄像头 ${streamWidth}×${streamHeight}...", false)

            // Setup hardware H.264 encoder with the exact supported camera size (landscape)
            try {
                setupEncoder(streamWidth, streamHeight)
            } catch (e: Exception) {
                Log.e(TAG, "Encoder setup failed, continuing preview only", e)
                onStateMessage("编码器初始化失败: ${e.message}", true)
                encoder = null
                encoderSurface = null
            }

            if (previewView.isAvailable && previewView.surfaceTexture != null) {
                previewView.surfaceTexture!!.setDefaultBufferSize(streamWidth, streamHeight)
                previewSurface = Surface(previewView.surfaceTexture)
                updatePreviewTransform()
            } else {
                onStateMessage("等待预览窗口就绪...", false)
            }

            manager.openCamera(cameraId, object : CameraDevice.StateCallback() {
                override fun onOpened(camera: CameraDevice) {
                    if (!running.get()) {
                        camera.close()
                        return
                    }
                    cameraDevice = camera
                    createCaptureSession(camera, withEncoder = (encoderSurface != null))
                }

                override fun onDisconnected(camera: CameraDevice) {
                    camera.close()
                    cameraDevice = null
                    onStateMessage("摄像头已断开", true)
                }

                override fun onError(camera: CameraDevice, error: Int) {
                    Log.e(TAG, "Camera error: $error")
                    camera.close()
                    cameraDevice = null
                    onStateMessage("摄像头打开失败 (错误码 $error)", true)
                }
            }, bgHandler)
        } catch (e: Exception) {
            Log.e(TAG, "openPipeline error", e)
            onStateMessage("启动摄像头异常: ${e.message}", true)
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
            // Disable B-frames & request lowest encoder latency
            setInteger(MediaFormat.KEY_PROFILE, MediaCodecInfo.CodecProfileLevel.AVCProfileBaseline)
            setInteger(MediaFormat.KEY_LEVEL, MediaCodecInfo.CodecProfileLevel.AVCLevel41)
            setInteger(MediaFormat.KEY_PRIORITY, 0) // real-time
            if (android.os.Build.VERSION.SDK_INT >= android.os.Build.VERSION_CODES.Q) {
                setInteger(MediaFormat.KEY_MAX_B_FRAMES, 0)
            }
            if (android.os.Build.VERSION.SDK_INT >= android.os.Build.VERSION_CODES.O) {
                setInteger(MediaFormat.KEY_LATENCY, 0)
            }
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

    private fun createCaptureSession(camera: CameraDevice, withEncoder: Boolean) {
        val targets = mutableListOf<Surface>()
        previewSurface?.let { if (it.isValid) targets.add(it) }
        if (withEncoder) {
            encoderSurface?.let { if (it.isValid) targets.add(it) }
        }
        if (targets.isEmpty()) {
            onStateMessage("没有可用的预览输出表面", true)
            return
        }

        val template = if (withEncoder) CameraDevice.TEMPLATE_RECORD else CameraDevice.TEMPLATE_PREVIEW
        @Suppress("DEPRECATION")
        camera.createCaptureSession(targets, object : CameraCaptureSession.StateCallback() {
            override fun onConfigured(session: CameraCaptureSession) {
                if (cameraDevice == null || !running.get()) return
                captureSession = session
                try {
                    val req = camera.createCaptureRequest(template).apply {
                        targets.forEach { addTarget(it) }
                        set(CaptureRequest.CONTROL_MODE, CaptureRequest.CONTROL_MODE_AUTO)
                        set(
                            CaptureRequest.CONTROL_AF_MODE,
                            CaptureRequest.CONTROL_AF_MODE_CONTINUOUS_VIDEO
                        )
                        // Let camera pick safe 30fps range if strict (30,30) fails on some devices
                        val chars = (context.getSystemService(Context.CAMERA_SERVICE) as CameraManager)
                            .getCameraCharacteristics(camera.id)
                        val ranges = chars.get(CameraCharacteristics.CONTROL_AE_AVAILABLE_TARGET_FPS_RANGES)
                        val fpsRange = ranges?.firstOrNull { it.lower == FPS && it.upper == FPS }
                            ?: ranges?.firstOrNull { it.upper == FPS }
                        if (fpsRange != null) {
                            set(CaptureRequest.CONTROL_AE_TARGET_FPS_RANGE, fpsRange)
                        }
                    }
                    session.setRepeatingRequest(req.build(), null, bgHandler)
                    updatePreviewTransform()
                    onStateMessage(
                        if (withEncoder) "摄像头就绪 (${streamWidth}×${streamHeight})" else "仅预览模式 (编码器降级)",
                        !withEncoder
                    )
                } catch (e: Exception) {
                    Log.e(TAG, "setRepeatingRequest failed", e)
                    onStateMessage("摄像头出流失败: ${e.message}", true)
                }
            }

            override fun onConfigureFailed(session: CameraCaptureSession) {
                Log.e(TAG, "CaptureSession configure failed (withEncoder=$withEncoder)")
                if (withEncoder && previewSurface != null) {
                    // Fallback to preview-only so the user still sees image and we know encoder surface failed
                    onStateMessage("录像会话配置失败，降级为预览模式", true)
                    createCaptureSession(camera, withEncoder = false)
                } else {
                    onStateMessage("摄像头会话配置失败", true)
                }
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

    private fun pickCompatibleSize(previewSizes: Array<Size>?, codecSizes: Array<Size>?): Size {
        val candidates = listOf(Size(1920, 1080), Size(1280, 720), Size(640, 480))
        if (!previewSizes.isNullOrEmpty() && !codecSizes.isNullOrEmpty()) {
            val pSet = previewSizes.toSet()
            val cSet = codecSizes.toSet()
            for (want in candidates) {
                if (pSet.contains(want) && cSet.contains(want)) return want
            }
            val common = pSet.intersect(cSet)
            if (common.isNotEmpty()) {
                return common.minByOrNull { kotlin.math.abs(it.width - 1920) + kotlin.math.abs(it.height - 1080) }!!
            }
        }
        if (!previewSizes.isNullOrEmpty()) {
            for (want in candidates) {
                if (previewSizes.contains(want)) return want
            }
            return previewSizes.minByOrNull { kotlin.math.abs(it.width - 1920) + kotlin.math.abs(it.height - 1080) }!!
        }
        return Size(1280, 720)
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
