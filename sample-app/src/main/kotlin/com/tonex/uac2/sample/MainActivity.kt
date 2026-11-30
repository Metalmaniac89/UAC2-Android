package com.tonex.uac2.sample

import android.content.ClipData
import android.content.ClipboardManager
import android.content.Context
import android.content.Intent
import android.hardware.usb.UsbDevice
import android.hardware.usb.UsbManager
import android.media.AudioAttributes
import android.media.MediaPlayer
import android.os.Bundle
import android.os.SystemClock
import android.util.Log
import android.widget.Toast
import androidx.activity.enableEdgeToEdge
import androidx.appcompat.app.AppCompatActivity
import androidx.core.content.FileProvider
import androidx.core.content.IntentCompat
import androidx.core.view.ViewCompat
import androidx.core.view.WindowInsetsCompat
import androidx.lifecycle.lifecycleScope
import com.tonex.uac2.AudioLevelMeter
import com.tonex.uac2.NativeUac2Bridge
import com.tonex.uac2.StereoAudioLevels
import com.tonex.uac2.Uac2CaptureConfig
import com.tonex.uac2.Uac2CaptureSession
import com.tonex.uac2.Uac2CaptureStats
import com.tonex.uac2.Uac2DeviceInfo
import com.tonex.uac2.Uac2ProbeReport
import com.tonex.uac2.Uac2UsbManager
import com.tonex.uac2.WavFileWriter
import com.tonex.uac2.WavFormat
import com.tonex.uac2.sample.databinding.ActivityMainBinding
import kotlinx.coroutines.Dispatchers
import kotlinx.coroutines.Job
import kotlinx.coroutines.NonCancellable
import kotlinx.coroutines.delay
import kotlinx.coroutines.isActive
import kotlinx.coroutines.launch
import kotlinx.coroutines.withContext
import java.io.File
import java.text.SimpleDateFormat
import java.util.Date
import java.util.Locale
import java.util.concurrent.atomic.AtomicBoolean
import kotlin.math.max
import kotlin.math.min
import kotlin.math.roundToInt

class MainActivity : AppCompatActivity(), Uac2UsbManager.Listener {

    private enum class PendingPermissionAction {
        NONE,
        PROBE,
        CAPTURE,
    }

    private lateinit var binding: ActivityMainBinding
    private lateinit var usbManager: Uac2UsbManager

    private var selectedDevice: Uac2DeviceInfo? = null
    private var lastReport: Uac2ProbeReport? = null
    private var pendingAction = PendingPermissionAction.NONE

    private var probeInProgress = false
    private var captureStarting = false
    private var captureStopping = false
    private var capturingDeviceId: Int? = null
    private var captureJob: Job? = null
    @Volatile
    private var activeSession: Uac2CaptureSession? = null

    private val recordingRequested = AtomicBoolean(false)
    private var lastWavFile: File? = null
    private var mediaPlayer: MediaPlayer? = null

    override fun onCreate(savedInstanceState: Bundle?) {
        enableEdgeToEdge()
        super.onCreate(savedInstanceState)
        binding = ActivityMainBinding.inflate(layoutInflater)
        setContentView(binding.root)

        ViewCompat.setOnApplyWindowInsetsListener(binding.rootScrollView) { view, insets ->
            val bars = insets.getInsets(
                WindowInsetsCompat.Type.systemBars() or WindowInsetsCompat.Type.displayCutout()
            )
            view.setPadding(bars.left, bars.top, bars.right, bars.bottom)
            insets
        }

        usbManager = Uac2UsbManager(this)
        usbManager.register(this)

        val libusbVersion = runCatching { NativeUac2Bridge.getLibusbVersion() }
            .getOrElse { "LOAD ERROR: ${it.message}" }
        binding.tvLibusbVersion.text = "Native libusb: $libusbVersion (Milestone 1 Capture & Probe)"

        binding.btnScan.setOnClickListener { refreshDevices() }
        binding.btnProbe.setOnClickListener { startProbeFlow() }
        binding.btnCopyJson.setOnClickListener { copyJsonToClipboard() }
        binding.btnShareReport.setOnClickListener { shareJsonReport() }

        binding.btnToggleCapture.setOnClickListener { toggleCaptureFlow() }
        binding.btnRecordWav.setOnClickListener { toggleWavRecording() }
        binding.btnPlayWav.setOnClickListener { toggleWavPlayback() }
        binding.btnShareWav.setOnClickListener { shareLastWav() }

        restoreLatestRecordedWav()
        refreshDevices(preferredDeviceFromIntent(intent))
        updateCaptureButtons()
    }

    override fun onNewIntent(intent: Intent) {
        super.onNewIntent(intent)
        setIntent(intent)
        refreshDevices(preferredDeviceFromIntent(intent))
    }

    override fun onDestroy() {
        stopWavPlayback()
        recordingRequested.set(false)
        captureJob?.cancel()
        val session = activeSession
        activeSession = null
        if (session != null) {
            // Guarantee native stop + libusb_close() + UsbDeviceConnection.close() off UI thread
            // if the coroutine hasn't already torn it down. Uac2CaptureSession.stop() is synchronized
            // and idempotent across concurrent callers.
            Thread({ session.stop() }, "uac2-destroy-stop").start()
        }
        usbManager.unregister()
        super.onDestroy()
    }

    override fun onDeviceAttached(device: Uac2DeviceInfo) {
        runOnUiThread {
            if (isDestroyed || isFinishing) return@runOnUiThread
            Toast.makeText(this, "Attached: ${device.displayName}", Toast.LENGTH_SHORT).show()
            refreshDevices(device.usbDevice)
        }
    }

    override fun onDeviceDetached(device: UsbDevice) {
        runOnUiThread {
            if (isDestroyed || isFinishing) return@runOnUiThread
            Toast.makeText(this, "Detached: ${device.deviceName}", Toast.LENGTH_SHORT).show()
            pendingAction = PendingPermissionAction.NONE
            if (capturingDeviceId == device.deviceId || activeSession?.usbDevice?.deviceId == device.deviceId) {
                stopCapture("USB device unplugged — stopped cleanly.")
            }
            refreshDevices()
        }
    }

    override fun onPermissionResult(device: Uac2DeviceInfo?, granted: Boolean) {
        runOnUiThread {
            if (isDestroyed || isFinishing) return@runOnUiThread
            val action = pendingAction
            pendingAction = PendingPermissionAction.NONE
            refreshDevices(device?.usbDevice)

            if (granted && device != null) {
                Toast.makeText(this, "USB permission granted", Toast.LENGTH_SHORT).show()
                when (action) {
                    PendingPermissionAction.PROBE -> runNativeProbe(device)
                    PendingPermissionAction.CAPTURE -> startCapture(device)
                    PendingPermissionAction.NONE -> Unit
                }
            } else {
                when (action) {
                    PendingPermissionAction.PROBE -> {
                        binding.tvSummary.text = "USB permission was denied or cancelled."
                    }
                    PendingPermissionAction.CAPTURE -> {
                        binding.tvCaptureFormat.text = "USB permission was denied or cancelled."
                    }
                    PendingPermissionAction.NONE -> Unit
                }
                Toast.makeText(this, "USB permission denied", Toast.LENGTH_LONG).show()
            }
        }
    }

    private fun preferredDeviceFromIntent(intent: Intent?): UsbDevice? {
        if (intent == null) return null
        return IntentCompat.getParcelableExtra(
            intent,
            UsbManager.EXTRA_DEVICE,
            UsbDevice::class.java,
        )
    }

    private fun isCaptureActive(): Boolean = captureStarting || captureJob?.isActive == true

    private fun isCaptureBusy(): Boolean =
        captureStarting || captureStopping || (captureJob?.isCompleted == false)

    private fun refreshDevices(preferred: UsbDevice? = null) {
        val devices = usbManager.listDevices(includeNonAudio = false)
        selectedDevice = preferred?.let { pref ->
            devices.firstOrNull { it.deviceId == pref.deviceId }
        } ?: devices.firstOrNull()

        if (devices.isEmpty()) {
            binding.tvDeviceStatus.text = getString(R.string.no_device)
        } else {
            binding.tvDeviceStatus.text = devices.joinToString("\n\n") { d ->
                val marker = if (d.deviceId == selectedDevice?.deviceId) "> " else "  "
                buildString {
                    append(marker).append(d.displayName)
                    append("\n  path=${d.deviceName} ifaces=${d.uniqueInterfaceCount} (${d.altInterfaceCount} alts) uac2=${d.hasUac2Interface}")
                    append("\n  permission=${if (d.hasPermission) "GRANTED" else "NOT GRANTED"}")
                }
            }
        }
        updateCaptureButtons()
    }

    private fun updateCaptureButtons() {
        val capturing = isCaptureActive()
        val busy = isCaptureBusy()
        val hasDevice = selectedDevice != null

        binding.btnProbe.isEnabled = hasDevice && !busy && !probeInProgress
        binding.btnToggleCapture.isEnabled = !probeInProgress && !captureStopping && (capturing || hasDevice)
        binding.btnToggleCapture.text = when {
            captureStopping -> getString(R.string.stop_capture)
            capturing -> getString(R.string.stop_capture)
            else -> getString(R.string.start_capture)
        }

        binding.btnRecordWav.isEnabled = activeSession != null && !captureStarting && !captureStopping
        if (!recordingRequested.get()) {
            binding.btnRecordWav.text = getString(R.string.record_10s_wav)
        }

        val hasWav = lastWavFile?.exists() == true && (lastWavFile?.length() ?: 0L) > 44L
        binding.btnPlayWav.isEnabled = hasWav
        binding.btnShareWav.isEnabled = hasWav
        binding.btnPlayWav.text = if (mediaPlayer != null) {
            getString(R.string.stop_playback)
        } else {
            getString(R.string.play_last_wav)
        }
    }

    // -------------------------------------------------------------------------
    // Milestone 1: Live UAC2 ISO IN Capture, Metering & 10s WAV Recording
    // -------------------------------------------------------------------------

    private fun toggleCaptureFlow() {
        if (probeInProgress || captureStopping) return
        if (isCaptureActive()) {
            stopCapture("Capture stopped.")
            return
        }

        val target = selectedDevice ?: run {
            refreshDevices()
            selectedDevice
        } ?: return

        if (!usbManager.hasPermission(target.usbDevice)) {
            pendingAction = PendingPermissionAction.CAPTURE
            binding.tvCaptureFormat.text = "Requesting Android USB permission for ${target.displayName}..."
            usbManager.requestPermission(target.usbDevice)
            return
        }
        startCapture(target)
    }

    private fun startCapture(target: Uac2DeviceInfo) {
        if (probeInProgress || isCaptureActive()) return

        val previousJob = captureJob?.takeUnless { it.isCompleted }
        stopWavPlayback()
        captureStarting = true
        captureStopping = false
        capturingDeviceId = target.deviceId
        recordingRequested.set(false)
        binding.tvCaptureFormat.text = "Starting native UAC2 ISO IN capture on ${target.displayName}..."
        resetMetersUi()
        updateCaptureButtons()

        var launchedJob: Job? = null
        launchedJob = lifecycleScope.launch {
            try {
                // Ensure any previous session's stop() & UsbDeviceConnection.close() has fully
                // finished before opening a new connection (e.g. rapid hot-unplug + replug).
                previousJob?.join()

                val openResult = try {
                    usbManager.openCaptureSession(
                        device = target.usbDevice,
                        config = Uac2CaptureConfig(
                            requestedSampleRateHz = 44100,
                            numUrbs = 12,
                            packetsPerUrb = 0, // auto: 32 microframes on HS/SS (4 ms/URB, 48 ms pipeline)
                            ringCapacityFrames = 16384, // ~371 ms @ 44.1 kHz
                        ),
                    )
                } finally {
                    if (captureJob === launchedJob) {
                        captureStarting = false
                        if (!isDestroyed && !isFinishing) {
                            updateCaptureButtons()
                        }
                    }
                }

                val session = openResult.getOrElse { err ->
                    Log.e(TAG, "Failed to start capture", err)
                    if (!isDestroyed && !isFinishing && captureJob === launchedJob) {
                        binding.tvCaptureFormat.text = "Capture start failed: ${err.message}"
                        Toast.makeText(this@MainActivity, "Capture failed: ${err.message}", Toast.LENGTH_LONG).show()
                        updateCaptureButtons()
                    }
                    return@launch
                }

                activeSession = session
                val info = session.streamInfo
                Log.i(TAG, "Capture session opened: ${info.formatSummary()}")
                if (!isDestroyed && !isFinishing && captureJob === launchedJob) {
                    binding.tvCaptureFormat.text =
                        "STREAMING: ${info.formatSummary()}" +
                            if (info.hasClockValid) " | clockValid=${info.clockValid}" else ""
                    updateCaptureButtons()
                }

                var disconnectReason: String? = null
                try {
                    disconnectReason = runCaptureConsumerLoop(session)
                } finally {
                    withContext(NonCancellable) {
                        recordingRequested.set(false)
                        withContext(Dispatchers.IO) {
                            session.stop()
                        }
                        if (activeSession === session) {
                            activeSession = null
                        }
                        withContext(Dispatchers.Main) {
                            if (!isDestroyed && !isFinishing && captureJob === launchedJob) {
                                if (disconnectReason != null) {
                                    binding.tvCaptureFormat.text = disconnectReason
                                    Toast.makeText(this@MainActivity, disconnectReason, Toast.LENGTH_SHORT).show()
                                } else if (!binding.tvCaptureFormat.text.startsWith("Capture stopped") &&
                                    !binding.tvCaptureFormat.text.startsWith("USB device")
                                ) {
                                    binding.tvCaptureFormat.text = getString(R.string.capture_idle)
                                }
                                resetMetersUi()
                            }
                        }
                    }
                }
            } finally {
                withContext(NonCancellable + Dispatchers.Main) {
                    if (captureJob === launchedJob) {
                        captureStarting = false
                        captureStopping = false
                        capturingDeviceId = null
                        if (!isDestroyed && !isFinishing) {
                            updateCaptureButtons()
                        }
                    }
                }
            }
        }
        captureJob = launchedJob
    }

    private fun stopCapture(statusMessage: String) {
        recordingRequested.set(false)
        binding.tvCaptureFormat.text = statusMessage
        val job = captureJob
        if (job != null && !job.isCompleted) {
            captureStopping = true
            updateCaptureButtons()
            job.cancel()
        }
    }

    private fun toggleWavRecording() {
        if (activeSession == null || captureStopping) return
        if (recordingRequested.get()) {
            recordingRequested.set(false)
            binding.btnRecordWav.text = getString(R.string.record_10s_wav)
        } else {
            stopWavPlayback()
            recordingRequested.set(true)
            binding.btnRecordWav.text = getString(R.string.stop_recording)
            binding.tvWavStatus.text = "Recording 10.0s stereo 16-bit PCM WAV..."
        }
    }

    /**
     * Pulls decoded float32 frames from the native SPSC ring buffer on [Dispatchers.IO] at ~50 Hz,
     * computes stereo L/R RMS & Peak levels, writes optional 10-second WAV recording, and updates UI.
     */
    private suspend fun runCaptureConsumerLoop(session: Uac2CaptureSession): String? =
        withContext(Dispatchers.IO) {
            val info = session.streamInfo
            val channels = max(1, info.channels)
            val sampleRateHz = max(8000, info.sampleRateHz)
            val pollMaxFrames = (sampleRateHz / 25).coerceIn(1024, 4096)
            val sampleBuf = FloatArray(pollMaxFrames * channels)
            val statsScratch = LongArray(Uac2CaptureStats.STATS_ARRAY_SIZE)
            val meterAcc = AudioLevelMeter.StereoAccumulator()

            var wavWriter: WavFileWriter? = null
            val targetRecordFrames = sampleRateHz.toLong() * WAV_RECORD_SECONDS.toLong()

            // Rolling ~500 ms window for smooth frames/sec throughput measurement
            var rateWindowStartNs = SystemClock.elapsedRealtimeNanos()
            var rateWindowStartFrames = 0L
            var measuredFramesPerSec = 0.0

            // Smoothed peak-hold (decays gently over UI ticks)
            var peakHoldLeftDb = StereoAudioLevels.MIN_DB
            var peakHoldRightDb = StereoAudioLevels.MIN_DB

            var stopReason: String? = null

            suspend fun finalizeWavWriter(
                writer: WavFileWriter,
                autoCompleted: Boolean,
                writeError: Throwable? = null,
            ) {
                val outFile = writer.file
                val frames = writer.framesWritten
                val closeError = runCatching { writer.close() }.exceptionOrNull()
                val firstError = writeError ?: closeError
                if (firstError != null) {
                    Log.e(TAG, "Failed to finalize WAV file ${outFile.name}", firstError)
                    if (frames == 0L) {
                        runCatching { outFile.delete() }
                    }
                    withContext(Dispatchers.Main) {
                        if (!isDestroyed && !isFinishing) {
                            binding.tvWavStatus.text = "WAV save failed: ${firstError.message}"
                            binding.btnRecordWav.text = getString(R.string.record_10s_wav)
                            updateCaptureButtons()
                        }
                    }
                    return
                }

                val durSec = frames.toDouble() / sampleRateHz.toDouble()
                val sizeKb = outFile.length() / 1024.0
                val summary = String.format(
                    Locale.US,
                    "Saved %s (%.2fs, %d Hz, %.1f KB)%s",
                    outFile.name,
                    durSec,
                    sampleRateHz,
                    sizeKb,
                    if (autoCompleted) " [10s complete]" else "",
                )
                Log.i(TAG, summary)
                withContext(Dispatchers.Main) {
                    if (!isDestroyed && !isFinishing) {
                        lastWavFile = outFile
                        binding.tvWavStatus.text = summary
                        binding.btnRecordWav.text = getString(R.string.record_10s_wav)
                        updateCaptureButtons()
                    }
                }
            }

            try {
                while (isActive && session.isOpen) {
                    // Start a new WAV recording if user tapped Record
                    if (recordingRequested.get() && wavWriter == null) {
                        val dir = File(filesDir, "recordings").apply { mkdirs() }
                        pruneOldFiles(dir, keepCount = 9)
                        val stamp = SimpleDateFormat("yyyyMMdd-HHmmss-SSS", Locale.US).format(Date())
                        val wavFile = File(dir, "tonex-uac2-${sampleRateHz}hz-$stamp.wav")
                        wavWriter = runCatching {
                            WavFileWriter(wavFile, sampleRateHz, channels, WavFormat.PCM_16)
                        }.onFailure { err ->
                            Log.e(TAG, "Failed to open WavFileWriter", err)
                            recordingRequested.set(false)
                            withContext(Dispatchers.Main) {
                                if (!isDestroyed && !isFinishing) {
                                    binding.tvWavStatus.text = "WAV open failed: ${err.message}"
                                    updateCaptureButtons()
                                }
                            }
                        }.getOrNull()
                    }

                    // Drain available audio chunks from the lock-free SPSC ring buffer
                    meterAcc.reset()

                    for (batch in 0 until 4) {
                        val got = session.readSamples(sampleBuf, pollMaxFrames)
                        if (got <= 0) break

                        meterAcc.addInterleaved(sampleBuf, got, channels)

                        // Write to active WAV file if recording
                        val writer = wavWriter
                        if (writer != null) {
                            val remaining = (targetRecordFrames - writer.framesWritten).coerceAtLeast(0L)
                            val toWrite = min(got.toLong(), remaining).toInt()
                            var writeErr: Throwable? = null
                            if (toWrite > 0) {
                                writeErr = runCatching {
                                    writer.writeFloatInterleaved(sampleBuf, toWrite)
                                }.exceptionOrNull()
                                if (writeErr != null) {
                                    Log.e(TAG, "WAV write error", writeErr)
                                    recordingRequested.set(false)
                                }
                            }
                            if (writeErr != null ||
                                writer.framesWritten >= targetRecordFrames ||
                                !recordingRequested.get()
                            ) {
                                val completed = writeErr == null && writer.framesWritten >= targetRecordFrames
                                recordingRequested.set(false)
                                wavWriter = null
                                finalizeWavWriter(writer, autoCompleted = completed, writeError = writeErr)
                            }
                        }

                        if (got < pollMaxFrames) break
                    }

                    // Handle user tapping Stop Rec during silence (when no frames arrived)
                    val activeWriter = wavWriter
                    if (activeWriter != null && !recordingRequested.get()) {
                        wavWriter = null
                        finalizeWavWriter(activeWriter, autoCompleted = false)
                    }

                    val stats = session.getStats(statsScratch)
                    val nowNs = SystemClock.elapsedRealtimeNanos()
                    if (stats != null) {
                        val dtNs = nowNs - rateWindowStartNs
                        if (dtNs >= 500_000_000L) {
                            val df = stats.totalFramesCaptured - rateWindowStartFrames
                            measuredFramesPerSec = df.toDouble() / (dtNs.toDouble() / 1_000_000_000.0)
                            rateWindowStartNs = nowNs
                            rateWindowStartFrames = stats.totalFramesCaptured
                        }
                    }

                    val levels = meterAcc.snapshot()
                    peakHoldLeftDb = max(levels.leftPeakDb, peakHoldLeftDb - PEAK_DECAY_DB_PER_TICK)
                        .coerceAtLeast(StereoAudioLevels.MIN_DB)
                    peakHoldRightDb = max(levels.rightPeakDb, peakHoldRightDb - PEAK_DECAY_DB_PER_TICK)
                        .coerceAtLeast(StereoAudioLevels.MIN_DB)

                    val recWriter = wavWriter
                    val recSeconds = recWriter?.let { it.framesWritten.toDouble() / sampleRateHz.toDouble() }

                    withContext(Dispatchers.Main) {
                        if (!isDestroyed && !isFinishing) {
                            updateMetersUi(levels.leftRmsDb, peakHoldLeftDb, levels.rightRmsDb, peakHoldRightDb)
                            if (stats != null) {
                                updateTelemetryUi(stats, info.ringCapacityFrames, measuredFramesPerSec)
                            }
                            if (recSeconds != null) {
                                binding.btnRecordWav.text = String.format(
                                    Locale.US,
                                    "Stop Rec (%.1fs / %ds)",
                                    recSeconds,
                                    WAV_RECORD_SECONDS,
                                )
                            }
                        }
                    }

                    if (stats != null && (stats.disconnected || !stats.running)) {
                        stopReason = if (stats.disconnected) {
                            "USB device disconnected — capture stopped cleanly."
                        } else {
                            "USB capture stream ended (lastErr=${stats.lastErrorCode})."
                        }
                        break
                    }

                    delay(POLL_INTERVAL_MS)
                }
            } finally {
                val dangling = wavWriter
                wavWriter = null
                if (dangling != null) {
                    withContext(NonCancellable) {
                        finalizeWavWriter(dangling, autoCompleted = false)
                    }
                }
            }
            stopReason
        }

    private fun dbToMeterProgress(db: Float): Int {
        // Maps [-60.0 dBFS, 0.0 dBFS] -> [0, 600]
        val clamped = db.coerceIn(-60.0f, 0.0f)
        return ((clamped + 60.0f) * 10.0f).roundToInt().coerceIn(0, 600)
    }

    private fun formatDb(db: Float): String =
        if (db <= StereoAudioLevels.MIN_DB + 0.5f) "-inf" else String.format(Locale.US, "%5.1f", db)

    private fun updateMetersUi(
        leftRmsDb: Float,
        leftPeakDb: Float,
        rightRmsDb: Float,
        rightPeakDb: Float,
    ) {
        binding.meterLeft.setProgressCompat(dbToMeterProgress(leftRmsDb), false)
        binding.meterRight.setProgressCompat(dbToMeterProgress(rightRmsDb), false)
        binding.tvMeterLeft.text = "${formatDb(leftRmsDb)} dB (pk ${formatDb(leftPeakDb)})"
        binding.tvMeterRight.text = "${formatDb(rightRmsDb)} dB (pk ${formatDb(rightPeakDb)})"
    }

    private fun resetMetersUi() {
        binding.meterLeft.setProgressCompat(0, false)
        binding.meterRight.setProgressCompat(0, false)
        binding.tvMeterLeft.text = "-inf dB (pk -inf)"
        binding.tvMeterRight.text = "-inf dB (pk -inf)"
    }

    private fun updateTelemetryUi(
        stats: Uac2CaptureStats,
        ringCapFrames: Int,
        measuredFramesPerSec: Double,
    ) {
        val rateStr = if (measuredFramesPerSec > 0.0) {
            String.format(Locale.US, "%,.0f", measuredFramesPerSec)
        } else {
            "--"
        }
        val ringPct = if (ringCapFrames > 0) {
            (stats.ringAvailableFrames * 100) / ringCapFrames
        } else {
            0
        }
        binding.tvTelemetry.text = String.format(
            Locale.US,
            "Rate: %s frames/s | Frames: %,d | XRUNs: %d (drop %d)\n" +
                "Pkts OK: %,d | Empty: %,d | PktErr: %d | UrbErr: %d | Ring: %d%% | URBs: %d",
            rateStr,
            stats.totalFramesCaptured,
            stats.ringOverruns,
            stats.ringDroppedFrames,
            stats.totalPacketsOk,
            stats.totalPacketsEmpty,
            stats.totalPacketErrors,
            stats.totalTransferErrors,
            ringPct,
            stats.inFlightUrbs,
        )
    }

    // -------------------------------------------------------------------------
    // WAV Playback & Share
    // -------------------------------------------------------------------------

    private fun restoreLatestRecordedWav() {
        val dir = File(filesDir, "recordings")
        val latest = dir.listFiles { f -> f.isFile && f.name.endsWith(".wav") }
            ?.maxByOrNull { it.lastModified() }
        if (latest != null && latest.length() > 44L) {
            lastWavFile = latest
            binding.tvWavStatus.text = String.format(
                Locale.US,
                "Last WAV: %s (%.1f KB)",
                latest.name,
                latest.length() / 1024.0,
            )
        }
    }

    private fun toggleWavPlayback() {
        if (mediaPlayer != null) {
            stopWavPlayback()
            return
        }
        val wavFile = lastWavFile?.takeIf { it.exists() && it.length() > 44L } ?: return

        var player: MediaPlayer? = null
        try {
            player = MediaPlayer().apply {
                setAudioAttributes(
                    AudioAttributes.Builder()
                        .setUsage(AudioAttributes.USAGE_MEDIA)
                        .setContentType(AudioAttributes.CONTENT_TYPE_MUSIC)
                        .build()
                )
                setDataSource(wavFile.absolutePath)
                setOnCompletionListener {
                    runOnUiThread {
                        stopWavPlayback()
                    }
                }
                setOnErrorListener { _, what, extra ->
                    Log.e(TAG, "MediaPlayer error what=$what extra=$extra")
                    runOnUiThread {
                        if (!isDestroyed && !isFinishing) {
                            Toast.makeText(
                                this@MainActivity,
                                "Playback error ($what/$extra)",
                                Toast.LENGTH_LONG,
                            ).show()
                        }
                        stopWavPlayback()
                    }
                    true
                }
                prepare()
                start()
            }
            mediaPlayer = player
            updateCaptureButtons()
        } catch (t: Throwable) {
            Log.e(TAG, "Failed to play WAV ${wavFile.name}", t)
            if (mediaPlayer !== player) {
                runCatching { player?.release() }
            }
            if (!isDestroyed && !isFinishing) {
                Toast.makeText(this, "Playback failed: ${t.message}", Toast.LENGTH_LONG).show()
            }
            stopWavPlayback()
        }
    }

    private fun stopWavPlayback() {
        val player = mediaPlayer
        mediaPlayer = null
        if (player != null) {
            runCatching {
                if (player.isPlaying) player.stop()
            }
            runCatching { player.release() }
        }
        if (::binding.isInitialized && !isDestroyed && !isFinishing) {
            updateCaptureButtons()
        }
    }

    private fun shareLastWav() {
        val wavFile = lastWavFile?.takeIf { it.exists() } ?: return
        runCatching {
            val uri = FileProvider.getUriForFile(
                this,
                "${packageName}.fileprovider",
                wavFile,
            )
            val shareIntent = Intent(Intent.ACTION_SEND).apply {
                type = "audio/wav"
                putExtra(Intent.EXTRA_SUBJECT, "TONEX UAC2 Capture (${wavFile.name})")
                putExtra(Intent.EXTRA_STREAM, uri)
                clipData = ClipData.newRawUri(wavFile.name, uri)
                addFlags(Intent.FLAG_GRANT_READ_URI_PERMISSION)
            }
            startActivity(Intent.createChooser(shareIntent, "Share Recorded WAV"))
        }.onFailure { err ->
            Toast.makeText(this, "Share WAV failed: ${err.message}", Toast.LENGTH_LONG).show()
        }
    }

    // -------------------------------------------------------------------------
    // Milestone 0: Non-destructive Descriptor Probe & JSON Export
    // -------------------------------------------------------------------------

    private fun startProbeFlow() {
        if (probeInProgress || isCaptureBusy()) return
        val target = selectedDevice ?: run {
            refreshDevices()
            selectedDevice
        } ?: return

        if (!usbManager.hasPermission(target.usbDevice)) {
            pendingAction = PendingPermissionAction.PROBE
            binding.tvSummary.text = "Requesting Android USB permission for ${target.displayName}..."
            usbManager.requestPermission(target.usbDevice)
            return
        }
        runNativeProbe(target)
    }

    private fun runNativeProbe(target: Uac2DeviceInfo) {
        if (probeInProgress || isCaptureBusy()) return
        val allowTempDetach = binding.swTempDetachClock.isChecked
        probeInProgress = true
        updateCaptureButtons()
        binding.tvSummary.text = "Probing ${target.displayName} via libusb_wrap_sys_device()..."

        lifecycleScope.launch {
            val result = try {
                usbManager.probeDevice(
                    device = target.usbDevice,
                    allowTemporaryDetachForClockQuery = allowTempDetach,
                )
            } finally {
                probeInProgress = false
                if (!isDestroyed && !isFinishing) {
                    updateCaptureButtons()
                }
            }
            if (isDestroyed || isFinishing) return@launch

            result.onSuccess { report ->
                lastReport = report
                binding.tvSummary.text = report.toHumanReadableSummary()
                binding.tvRawJson.text = report.prettyJson
                binding.btnCopyJson.isEnabled = true
                binding.btnShareReport.isEnabled = true
                Log.i(TAG, "UAC2 probe succeeded:\n${report.toHumanReadableSummary()}")
            }.onFailure { err ->
                lastReport = null
                binding.tvSummary.text = "Probe failed: ${err::class.java.simpleName}: ${err.message}"
                binding.tvRawJson.text = "{}"
                binding.btnCopyJson.isEnabled = false
                binding.btnShareReport.isEnabled = false
                Log.e(TAG, "UAC2 probe failed", err)
            }
        }
    }

    private fun copyJsonToClipboard() {
        val report = lastReport ?: return
        val clipboard = getSystemService(Context.CLIPBOARD_SERVICE) as ClipboardManager
        clipboard.setPrimaryClip(ClipData.newPlainText("uac2-probe-report.json", report.prettyJson))
        Toast.makeText(this, "Copied UAC2 JSON report to clipboard", Toast.LENGTH_SHORT).show()
    }

    private fun shareJsonReport() {
        val report = lastReport ?: return
        lifecycleScope.launch {
            val writeResult = withContext(Dispatchers.IO) {
                runCatching {
                    val dir = File(cacheDir, "reports").apply { mkdirs() }
                    pruneOldFiles(dir, keepCount = 5)
                    val stamp = SimpleDateFormat("yyyyMMdd-HHmmss", Locale.US).format(Date())
                    val safeVidPid = report.vidPid.replace(':', '_')
                    val outFile = File(dir, "uac2-probe-${safeVidPid}-$stamp.json")
                    outFile.writeText(report.prettyJson)
                    outFile
                }
            }
            if (isDestroyed || isFinishing) return@launch

            writeResult.onSuccess { outFile ->
                runCatching {
                    val uri = FileProvider.getUriForFile(
                        this@MainActivity,
                        "${packageName}.fileprovider",
                        outFile,
                    )
                    val shareIntent = Intent(Intent.ACTION_SEND).apply {
                        type = "application/json"
                        putExtra(Intent.EXTRA_SUBJECT, "UAC2 Probe Report (${report.vidPid})")
                        putExtra(Intent.EXTRA_TEXT, report.toHumanReadableSummary())
                        putExtra(Intent.EXTRA_STREAM, uri)
                        clipData = ClipData.newRawUri("uac2-probe-report.json", uri)
                        addFlags(Intent.FLAG_GRANT_READ_URI_PERMISSION)
                    }
                    startActivity(Intent.createChooser(shareIntent, "Share UAC2 Probe Report"))
                }.onFailure { err ->
                    Toast.makeText(this@MainActivity, "Share failed: ${err.message}", Toast.LENGTH_LONG).show()
                }
            }.onFailure { err ->
                Toast.makeText(this@MainActivity, "Failed to write report: ${err.message}", Toast.LENGTH_LONG).show()
            }
        }
    }

    private fun pruneOldFiles(dir: File, keepCount: Int) {
        val existing = dir.listFiles()?.sortedByDescending { it.lastModified() } ?: return
        existing.drop(keepCount).forEach { runCatching { it.delete() } }
    }

    companion object {
        private const val TAG = "ToneXUac2Sample"
        private const val POLL_INTERVAL_MS = 18L
        private const val WAV_RECORD_SECONDS = 10
        private const val PEAK_DECAY_DB_PER_TICK = 0.8f
    }
}
