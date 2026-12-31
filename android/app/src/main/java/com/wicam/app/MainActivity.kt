package com.wicam.app

import android.Manifest
import android.content.Intent
import android.content.pm.PackageManager
import android.graphics.SurfaceTexture
import android.os.Build
import android.os.Bundle
import android.view.TextureView
import android.view.View
import android.view.WindowManager
import android.widget.Button
import android.widget.EditText
import android.widget.FrameLayout
import android.widget.TextView
import android.widget.Toast
import androidx.activity.result.contract.ActivityResultContracts
import androidx.appcompat.app.AppCompatActivity
import androidx.core.content.ContextCompat
import org.json.JSONObject

class MainActivity : AppCompatActivity() {

    private lateinit var previewView: TextureView
    private lateinit var tvStatus: TextView
    private lateinit var tvInfo: TextView
    private lateinit var etServerIp: EditText
    private lateinit var btnConnect: Button
    private lateinit var btnSwitchCam: Button
    private lateinit var btnOrientation: Button
    private lateinit var btnRotate: Button
    private lateinit var btnMirror: Button
    private lateinit var btnAudio: Button
    private lateinit var btnDim: Button
    private lateinit var dimOverlay: FrameLayout

    private lateinit var networkClient: NetworkClient
    private lateinit var cameraStreamer: CameraStreamer
    private lateinit var audioStreamer: AudioStreamer

    private var audioEnabled = true
    private var pipelineStarted = false

    private val prefs by lazy { getSharedPreferences("wicam_prefs", MODE_PRIVATE) }

    private val permissionLauncher = registerForActivityResult(
        ActivityResultContracts.RequestMultiplePermissions()
    ) { results ->
        val camOk = results[Manifest.permission.CAMERA] == true ||
            ContextCompat.checkSelfPermission(this, Manifest.permission.CAMERA) == PackageManager.PERMISSION_GRANTED
        if (camOk) {
            startAll()
        } else {
            Toast.makeText(this, "需要摄像头权限才能使用 WiCam", Toast.LENGTH_LONG).show()
        }
    }

    override fun onCreate(savedInstanceState: Bundle?) {
        super.onCreate(savedInstanceState)
        window.addFlags(WindowManager.LayoutParams.FLAG_KEEP_SCREEN_ON)
        setContentView(R.layout.activity_main)

        bindViews()
        restorePrefs()
        initComponents()
        setupListeners()
        requestPermissionsAndStart()
    }

    private fun bindViews() {
        previewView = findViewById(R.id.previewView)
        tvStatus = findViewById(R.id.tvStatus)
        tvInfo = findViewById(R.id.tvInfo)
        etServerIp = findViewById(R.id.etServerIp)
        btnConnect = findViewById(R.id.btnConnect)
        btnSwitchCam = findViewById(R.id.btnSwitchCam)
        btnOrientation = findViewById(R.id.btnOrientation)
        btnRotate = findViewById(R.id.btnRotate)
        btnMirror = findViewById(R.id.btnMirror)
        btnAudio = findViewById(R.id.btnAudio)
        btnDim = findViewById(R.id.btnDim)
        dimOverlay = findViewById(R.id.dimOverlay)
    }

    private fun restorePrefs() {
        val lastIp = prefs.getString("last_ip", "") ?: ""
        etServerIp.setText(lastIp)
    }

    private fun initComponents() {
        networkClient = NetworkClient(
            onConnected = { ip, name ->
                prefs.edit().putString("last_ip", ip).apply()
                runOnUiThread {
                    tvStatus.text = "● 已连接：$name ($ip)"
                    tvStatus.setTextColor(0xFF4ADE80.toInt())
                    sendDeviceInfo()
                }
            },
            onDisconnected = { reason ->
                runOnUiThread {
                    tvStatus.text = "● $reason"
                    tvStatus.setTextColor(0xFFFACC15.toInt())
                }
            },
            onControlCommand = { json ->
                runOnUiThread { handleRemoteCommand(json) }
            }
        )

        cameraStreamer = CameraStreamer(
            context = this,
            previewView = previewView,
            onEncodedFrame = { data, isKey, isPortrait, ts ->
                var flags = 0
                if (isKey) flags = flags or Protocol.FLAG_KEYFRAME
                if (isPortrait) flags = flags or Protocol.FLAG_PORTRAIT
                networkClient.sendPacket(Protocol.TYPE_VIDEO, flags, ts, data)
            },
            onStateMessage = { message, isError ->
                runOnUiThread {
                    if (isError) {
                        tvInfo.text = "⚠ $message"
                        tvInfo.setTextColor(0xFFF87171.toInt())
                    } else if (!networkClient.isConnected()) {
                        tvInfo.text = message
                        tvInfo.setTextColor(0xFFCBD5E1.toInt())
                    }
                }
            }
        )

        audioStreamer = AudioStreamer { data, length, ts ->
            if (audioEnabled) {
                networkClient.sendPacket(Protocol.TYPE_AUDIO, 0, ts, data, length)
            }
        }
    }

    private fun setupListeners() {
        btnConnect.setOnClickListener {
            val ip = etServerIp.text.toString().trim()
            prefs.edit().putString("last_ip", ip).apply()
            networkClient.stop()
            tvStatus.text = if (ip.isEmpty()) "● 正在自动发现同 Wi-Fi 电脑..." else "● 正在连接 $ip..."
            tvStatus.setTextColor(0xFFFACC15.toInt())
            networkClient.start(ip)
        }

        btnSwitchCam.setOnClickListener {
            cameraStreamer.useFrontCamera = !cameraStreamer.useFrontCamera
            cameraStreamer.restart()
            updateInfoUi()
            sendDeviceInfo()
        }

        btnOrientation.setOnClickListener {
            cameraStreamer.isPortraitMode = !cameraStreamer.isPortraitMode
            cameraStreamer.restart()
            updateInfoUi()
            sendDeviceInfo()
        }

        btnRotate.setOnClickListener {
            cameraStreamer.rotationDegrees = (cameraStreamer.rotationDegrees + 90) % 360
            updateInfoUi()
            sendDeviceInfo()
        }

        btnMirror.setOnClickListener {
            cameraStreamer.mirrorHorizontal = !cameraStreamer.mirrorHorizontal
            cameraStreamer.updatePreviewTransform()
            updateInfoUi()
            sendDeviceInfo()
        }

        btnAudio.setOnClickListener {
            audioEnabled = !audioEnabled
            audioStreamer.muted = !audioEnabled
            updateInfoUi()
            sendDeviceInfo()
        }

        btnDim.setOnClickListener {
            dimOverlay.visibility = View.VISIBLE
            setScreenBrightness(0.01f)
        }

        dimOverlay.setOnClickListener {
            dimOverlay.visibility = View.GONE
            setScreenBrightness(-1f)
        }

        previewView.surfaceTextureListener = object : TextureView.SurfaceTextureListener {
            override fun onSurfaceTextureAvailable(surface: SurfaceTexture, width: Int, height: Int) {
                if (pipelineStarted) {
                    cameraStreamer.start()
                }
            }
            override fun onSurfaceTextureSizeChanged(surface: SurfaceTexture, width: Int, height: Int) {
                cameraStreamer.updatePreviewTransform()
            }
            override fun onSurfaceTextureDestroyed(surface: SurfaceTexture): Boolean = true
            override fun onSurfaceTextureUpdated(surface: SurfaceTexture) {}
        }
    }

    private fun handleRemoteCommand(json: JSONObject) {
        when (json.optString("cmd")) {
            "switch_camera" -> {
                cameraStreamer.useFrontCamera = !cameraStreamer.useFrontCamera
                cameraStreamer.restart()
            }
            "toggle_orientation" -> {
                cameraStreamer.isPortraitMode = !cameraStreamer.isPortraitMode
                cameraStreamer.restart()
            }
            "set_orientation" -> {
                cameraStreamer.isPortraitMode = json.optBoolean("portrait", true)
                cameraStreamer.restart()
            }
            "rotate" -> {
                cameraStreamer.rotationDegrees = json.optInt("degrees", (cameraStreamer.rotationDegrees + 90) % 360) % 360
            }
            "mirror" -> {
                cameraStreamer.mirrorHorizontal = json.optBoolean("enabled", !cameraStreamer.mirrorHorizontal)
            }
            "audio" -> {
                audioEnabled = json.optBoolean("enabled", !audioEnabled)
                audioStreamer.muted = !audioEnabled
            }
        }
        updateInfoUi()
        sendDeviceInfo()
    }

    private fun sendDeviceInfo() {
        val info = JSONObject().apply {
            put("model", "${Build.MANUFACTURER} ${Build.MODEL}")
            put("frontCamera", cameraStreamer.useFrontCamera)
            put("portrait", cameraStreamer.isPortraitMode)
            put("sensorOrientation", cameraStreamer.sensorOrientation)
            put("rotation", cameraStreamer.rotationDegrees)
            put("mirror", cameraStreamer.mirrorHorizontal)
            put("audio", audioEnabled)
        }
        networkClient.sendJson(Protocol.TYPE_DEVICE_INFO, info)
    }

    private fun updateInfoUi() {
        val mode = if (cameraStreamer.isPortraitMode) "竖屏 1080×1920" else "横屏 1920×1080"
        val cam = if (cameraStreamer.useFrontCamera) "前置" else "后置"
        val audio = if (audioEnabled) "开" else "关"
        btnOrientation.text = if (cameraStreamer.isPortraitMode) "竖屏9:16" else "横屏16:9"
        btnRotate.text = "旋转 ${cameraStreamer.rotationDegrees}°"
        btnMirror.text = if (cameraStreamer.mirrorHorizontal) "镜像: 开" else "镜像: 关"
        btnAudio.text = "麦克风: $audio"
        tvInfo.text = "$cam · $mode · 30FPS · 音频$audio"
    }

    private fun setScreenBrightness(value: Float) {
        val lp = window.attributes
        lp.screenBrightness = value
        window.attributes = lp
    }

    private fun requestPermissionsAndStart() {
        val needed = mutableListOf<String>()
        if (ContextCompat.checkSelfPermission(this, Manifest.permission.CAMERA) != PackageManager.PERMISSION_GRANTED) {
            needed.add(Manifest.permission.CAMERA)
        }
        if (ContextCompat.checkSelfPermission(this, Manifest.permission.RECORD_AUDIO) != PackageManager.PERMISSION_GRANTED) {
            needed.add(Manifest.permission.RECORD_AUDIO)
        }
        if (Build.VERSION.SDK_INT >= 33 &&
            ContextCompat.checkSelfPermission(this, Manifest.permission.POST_NOTIFICATIONS) != PackageManager.PERMISSION_GRANTED
        ) {
            needed.add(Manifest.permission.POST_NOTIFICATIONS)
        }
        if (needed.isEmpty()) {
            startAll()
        } else {
            permissionLauncher.launch(needed.toTypedArray())
        }
    }

    private fun startAll() {
        if (pipelineStarted) return
        pipelineStarted = true
        updateInfoUi()

        val svcIntent = Intent(this, WicamService::class.java)
        if (Build.VERSION.SDK_INT >= Build.VERSION_CODES.O) {
            startForegroundService(svcIntent)
        } else {
            startService(svcIntent)
        }

        if (previewView.isAvailable) {
            cameraStreamer.start()
        }
        if (ContextCompat.checkSelfPermission(this, Manifest.permission.RECORD_AUDIO) == PackageManager.PERMISSION_GRANTED) {
            audioStreamer.start()
        }
        networkClient.start(etServerIp.text.toString().trim())
    }

    override fun onDestroy() {
        if (pipelineStarted) {
            networkClient.stop()
            audioStreamer.stop()
            cameraStreamer.stop()
            stopService(Intent(this, WicamService::class.java))
        }
        super.onDestroy()
    }
}
