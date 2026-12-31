package com.wicam.app

import android.annotation.SuppressLint
import android.media.AudioFormat
import android.media.AudioRecord
import android.media.MediaRecorder
import android.util.Log
import java.util.concurrent.atomic.AtomicBoolean

class AudioStreamer(
    private val onAudioChunk: (data: ByteArray, length: Int, timestampUs: Long) -> Unit
) {
    companion object {
        private const val TAG = "WiCamAudio"
        const val SAMPLE_RATE = 48000
        const val CHANNEL_CONFIG = AudioFormat.CHANNEL_IN_MONO
        const val AUDIO_FORMAT = AudioFormat.ENCODING_PCM_16BIT
        // 20ms frame at 48kHz 16-bit mono = 960 samples * 2 bytes = 1920 bytes
        const val CHUNK_BYTES = 1920
    }

    private val running = AtomicBoolean(false)
    @Volatile var muted: Boolean = false
    private var worker: Thread? = null
    private var audioRecord: AudioRecord? = null

    @SuppressLint("MissingPermission")
    fun start() {
        if (running.getAndSet(true)) return
        worker = Thread({
            try {
                val minBuf = AudioRecord.getMinBufferSize(SAMPLE_RATE, CHANNEL_CONFIG, AUDIO_FORMAT)
                val bufSize = maxOf(minBuf * 2, CHUNK_BYTES * 4)
                val recorder = AudioRecord(
                    MediaRecorder.AudioSource.MIC,
                    SAMPLE_RATE,
                    CHANNEL_CONFIG,
                    AUDIO_FORMAT,
                    bufSize
                )
                if (recorder.state != AudioRecord.STATE_INITIALIZED) {
                    Log.e(TAG, "AudioRecord init failed")
                    recorder.release()
                    running.set(false)
                    return@Thread
                }
                audioRecord = recorder
                recorder.startRecording()

                val buffer = ByteArray(CHUNK_BYTES)
                while (running.get()) {
                    val read = recorder.read(buffer, 0, buffer.size)
                    if (read > 0 && !muted) {
                        val copy = buffer.copyOf(read)
                        onAudioChunk(copy, read, System.nanoTime() / 1000L)
                    }
                }
            } catch (e: Exception) {
                Log.e(TAG, "Audio capture error", e)
            } finally {
                try {
                    audioRecord?.stop()
                } catch (_: Exception) {}
                try {
                    audioRecord?.release()
                } catch (_: Exception) {}
                audioRecord = null
                running.set(false)
            }
        }, "WiCam-AudioThread").apply {
            priority = Thread.MAX_PRIORITY - 1
            start()
        }
    }

    fun stop() {
        running.set(false)
        try {
            worker?.join(800)
        } catch (_: Exception) {}
        worker = null
    }
}
