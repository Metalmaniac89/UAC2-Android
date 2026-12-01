package com.tonex.uac2.sample

import android.content.ClipData
import android.content.ClipboardManager
import android.content.Context
import android.content.Intent
import android.hardware.usb.UsbDevice
import android.hardware.usb.UsbManager
import android.media.AudioAttributes
import android.media.AudioDeviceInfo
import android.media.AudioFormat
import android.media.AudioManager
import android.media.AudioTrack
import android.media.MediaPlayer
import android.os.Build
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
import com.tonex.uac2.WavFileReader
import com.tonex.uac2.WavFileWriter
import com.tonex.uac2.WavFormat
import com.tonex.uac2.sample.databinding.ActivityMainBinding
import kotlinx.coroutines.CancellationException
import kotlinx.coroutines.CoroutineStart
import kotlinx.coroutines.Dispatchers
import kotlinx.coroutines.Job
import kotlinx.coroutines.NonCancellable
import kotlinx.coroutines.currentCoroutineContext
import kotlinx.coroutines.delay
import kotlinx.coroutines.isActive
import kotlinx.coroutines.launch
import kotlinx.coroutines.withContext
import java.io.File
import java.text.SimpleDateFormat
import java.util.Date
import java.util.Locale
import java.util.concurrent.atomic.AtomicBoolean
import kotlin.math.PI
import kotlin.math.max
import kotlin.math.min
import kotlin.math.roundToInt
import kotlin.math.sin

class MainActivity : AppCompatActivity(), Uac2UsbManager.Listener {

    private enum class PendingPermissionAction {
        NONE,
        PROBE,
        CAPTURE,
    }

    private enum class PlaybackMode {
        NONE,
        USB_WAV,
        USB_TONE,
        SPEAKER_MEDIA_PLAYER,
        SPEAKER_AUDIO_TRACK,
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
    private val record24BitEnabled = AtomicBoolean(false)
    private val loopWavEnabled = AtomicBoolean(false)
    private val monitorThruEnabled = AtomicBoolean(false)

    private var lastWavFile: File? = null
    @Volatile
    private var currentlyPlayingWavFile: File? = null

    private var playbackMode: PlaybackMode = PlaybackMode.NONE
    private var playbackJob: Job? = null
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
        binding.tvLibusbVersion.text = "Native libusb: $libusbVersion (Milestone 2 Full-Duplex)"

        binding.btnScan.setOnClickListener { refreshDevices() }
        binding.btnProbe.setOnClickListener { startProbeFlow() }
        binding.btnCopyJson.setOnClickListener { copyJsonToClipboard() }
        binding.btnShareReport.setOnClickListener { shareJsonReport() }

        binding.btnToggleCapture.setOnClickListener { toggleCaptureFlow() }
        binding.btnRecordWav.setOnClickListener { toggleWavRecording() }
        binding.btnPlayWav.setOnClickListener { toggleWavPlayback() }
        binding.btnTestTone.setOnClickListener { toggleTestTone() }
        binding.btnShareWav.setOnClickListener { shareLastWav() }

        binding.swWav24Bit.setOnCheckedChangeListener { _, isChecked ->
            record24BitEnabled.set(isChecked)
        }
        binding.swLoopWav.setOnCheckedChangeListener { _, isChecked ->
            loopWavEnabled.set(isChecked)
            mediaPlayer?.let { mp -> runCatching { mp.isLooping = isChecked } }
        }
        binding.swMonitorThru.setOnCheckedChangeListener { _, isChecked ->
            if (isChecked) {
                val previousUsbPlayback =
                    if (playbackMode == PlaybackMode.USB_WAV || playbackMode == PlaybackMode.USB_TONE) {
                        val prev = stopAllPlaybackInternal()
                        if (!isDestroyed && !isFinishing) {
                            updateCaptureButtons()
                        }
                        prev
                    } else {
                        null
                    }
                if (previousUsbPlayback != null && !previousUsbPlayback.isCompleted) {
                    lifecycleScope.launch {
                        previousUsbPlayback.join()
                        if (!isDestroyed && !isFinishing &&
                            binding.swMonitorThru.isChecked &&
                            activeSession?.isOpen == true &&
                            activeSession?.isPlaybackEnabled == true &&
                            playbackMode != PlaybackMode.USB_WAV &&
                            playbackMode != PlaybackMode.USB_TONE
                        ) {
                            monitorThruEnabled.set(true)
                        }
                    }
                } else {
                    monitorThruEnabled.set(true)
                }
            } else {
                monitorThruEnabled.set(false)
                activeSession?.finishPlayback()
            }
        }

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
        monitorThruEnabled.set(false)
        stopAllPlayback()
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

    private fun isWavPlaying(): Boolean =
        playbackMode == PlaybackMode.USB_WAV ||
            playbackMode == PlaybackMode.SPEAKER_MEDIA_PLAYER ||
            playbackMode == PlaybackMode.SPEAKER_AUDIO_TRACK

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
        val session = activeSession
        val hasFullDuplexOut = session != null && session.isPlaybackEnabled && !captureStarting && !captureStopping

        binding.btnProbe.isEnabled = hasDevice && !busy && !probeInProgress
        binding.btnToggleCapture.isEnabled = !probeInProgress && !captureStopping && (capturing || hasDevice)
        binding.btnToggleCapture.text = when {
            captureStopping -> getString(R.string.stop_capture)
            capturing -> getString(R.string.stop_capture)
            else -> getString(R.string.start_capture)
        }

        binding.btnRecordWav.isEnabled = session != null && !captureStarting && !captureStopping
        if (!recordingRequested.get()) {
            binding.btnRecordWav.text = getString(R.string.record_10s_wav)
        }

        binding.btnTestTone.isEnabled = hasFullDuplexOut || playbackMode == PlaybackMode.USB_TONE
        binding.btnTestTone.text = if (playbackMode == PlaybackMode.USB_TONE) {
            getString(R.string.stop_tone)
        } else {
            getString(R.string.start_tone)
        }

        binding.swMonitorThru.isEnabled = hasFullDuplexOut
        if (!hasFullDuplexOut && binding.swMonitorThru.isChecked) {
            binding.swMonitorThru.isChecked = false
            monitorThruEnabled.set(false)
        }

        val hasWav = lastWavFile?.exists() == true && (lastWavFile?.length() ?: 0L) > 44L
        binding.btnPlayWav.isEnabled = hasWav || isWavPlaying()
        binding.btnShareWav.isEnabled = hasWav
        binding.btnPlayWav.text = if (isWavPlaying()) {
            getString(R.string.stop_playback)
        } else {
            getString(R.string.play_last_wav)
        }
    }

    // -------------------------------------------------------------------------
    // Milestone 2: Full-Duplex UAC2 Capture + Playback, Metering & WAV Recorder
    // -------------------------------------------------------------------------

    private fun toggleCaptureFlow() {
        if (probeInProgress || captureStopping) return
        if (isCaptureActive()) {
            stopCapture("Full-duplex session stopped.")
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
        stopAllPlayback()
        monitorThruEnabled.set(false)
        if (binding.swMonitorThru.isChecked) {
            binding.swMonitorThru.isChecked = false
        }
        captureStarting = true
        captureStopping = false
        capturingDeviceId = target.deviceId
        recordingRequested.set(false)
        binding.tvCaptureFormat.text = "Starting native UAC2 full-duplex stream on ${target.displayName}..."
        resetMetersUi()
        updateCaptureButtons()

        var launchedJob: Job? = null
        launchedJob = lifecycleScope.launch(start = CoroutineStart.LAZY) {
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
                            enablePlayback = true,
                            playbackRingCapacityFrames = 16384,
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
                    Log.e(TAG, "Failed to start full-duplex session", err)
                    if (!isDestroyed && !isFinishing && captureJob === launchedJob) {
                        binding.tvCaptureFormat.text = "Start failed: ${err.message}"
                        Toast.makeText(this@MainActivity, "Start failed: ${err.message}", Toast.LENGTH_LONG).show()
                        updateCaptureButtons()
                    }
                    return@launch
                }

                activeSession = session
                val info = session.streamInfo
                Log.i(TAG, "UAC2 session opened: ${info.formatSummary()}")
                if (!isDestroyed && !isFinishing && captureJob === launchedJob) {
                    val modeTag = if (info.playbackEnabled) "FULL-DUPLEX" else "CAPTURE-ONLY"
                    binding.tvCaptureFormat.text =
                        "$modeTag: ${info.formatSummary()}" +
                            if (info.hasClockValid) " | clockValid=${info.clockValid}" else ""
                    updateCaptureButtons()
                }

                var disconnectReason: String? = null
                try {
                    disconnectReason = runCaptureConsumerLoop(session)
                } finally {
                    withContext(NonCancellable) {
                        recordingRequested.set(false)
                        monitorThruEnabled.set(false)
                        val cancelledUsbPlayback = withContext(Dispatchers.Main) {
                            if (playbackMode == PlaybackMode.USB_WAV || playbackMode == PlaybackMode.USB_TONE) {
                                val prev = stopAllPlaybackInternal()
                                if (!isDestroyed && !isFinishing) {
                                    updateCaptureButtons()
                                }
                                prev
                            } else {
                                null
                            }
                        }
                        cancelledUsbPlayback?.join()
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
                                } else if (!binding.tvCaptureFormat.text.startsWith("Full-duplex session stopped") &&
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
        launchedJob.start()
    }

    private fun stopCapture(statusMessage: String) {
        recordingRequested.set(false)
        monitorThruEnabled.set(false)
        if (playbackMode == PlaybackMode.USB_WAV || playbackMode == PlaybackMode.USB_TONE) {
            stopAllPlayback()
        }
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
            val bitsLabel = if (record24BitEnabled.get()) "24-bit" else "16-bit"
            recordingRequested.set(true)
            binding.btnRecordWav.text = getString(R.string.stop_recording)
            binding.tvWavStatus.text = "Recording 10.0s stereo $bitsLabel PCM WAV..."
        }
    }

    /**
     * Pulls decoded float32 frames from the native capture SPSC ring buffer on [Dispatchers.IO]
     * at ~50 Hz, computes stereo L/R RMS & Peak levels, optionally feeds Monitor Thru into the
     * playback ring, writes optional 10-second WAV recording (16-bit or 24-bit), and updates UI.
     */
    private suspend fun runCaptureConsumerLoop(session: Uac2CaptureSession): String? =
        withContext(Dispatchers.IO) {
            val info = session.streamInfo
            val channels = max(1, info.channels)
            val pbChannels = max(1, info.playbackChannels.takeIf { it > 0 } ?: channels)
            val sampleRateHz = max(8000, info.sampleRateHz)
            val pollMaxFrames = (sampleRateHz / 25).coerceIn(1024, 4096)
            val sampleBuf = FloatArray(pollMaxFrames * channels)
            val monitorBuf = FloatArray(pollMaxFrames * pbChannels)
            val monitorPrefillSilence = FloatArray(MONITOR_THRU_PREFILL_FRAMES * pbChannels)
            val statsScratch = LongArray(Uac2CaptureStats.STATS_ARRAY_SIZE)
            val meterAcc = AudioLevelMeter.StereoAccumulator()

            var monitorThruPrimed = false
            var wavWriter: WavFileWriter? = null
            var activeWavFormat = WavFormat.PCM_16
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
                format: WavFormat,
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
                    "Saved %s (%.2fs, %d Hz, %d-bit, %.1f KB)%s",
                    outFile.name,
                    durSec,
                    sampleRateHz,
                    format.bitsPerSample,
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
                    if (!monitorThruEnabled.get()) {
                        monitorThruPrimed = false
                    }

                    // Start a new WAV recording if user tapped Record
                    if (recordingRequested.get() && wavWriter == null) {
                        val dir = File(filesDir, "recordings").apply { mkdirs() }
                        pruneOldFiles(dir, keepCount = 9, protectedFile = currentlyPlayingWavFile)
                        val stamp = SimpleDateFormat("yyyyMMdd-HHmmss-SSS", Locale.US).format(Date())
                        val fmt = if (record24BitEnabled.get()) WavFormat.PCM_24 else WavFormat.PCM_16
                        val wavFile = File(dir, "tonex-uac2-${sampleRateHz}hz-${fmt.bitsPerSample}b-$stamp.wav")
                        activeWavFormat = fmt
                        wavWriter = runCatching {
                            WavFileWriter(wavFile, sampleRateHz, channels, fmt)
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

                    // Drain available audio chunks from the lock-free capture SPSC ring buffer
                    meterAcc.reset()

                    for (batch in 0 until 4) {
                        val got = session.readSamples(sampleBuf, pollMaxFrames)
                        if (got <= 0) break

                        meterAcc.addInterleaved(sampleBuf, got, channels)

                        // Optional Monitor Thru (Capture -> TONEX Plug Headphones @ -6 dB gain)
                        if (monitorThruEnabled.get() && session.isPlaybackEnabled) {
                            if (!monitorThruPrimed) {
                                // Pre-prime playback ring with ~35 ms silence cushion so 18 ms
                                // Kotlin polling jitter never underruns the crystal-locked ISO OUT ring.
                                session.writePlaybackSamples(
                                    monitorPrefillSilence,
                                    MONITOR_THRU_PREFILL_FRAMES,
                                )
                                monitorThruPrimed = true
                            }
                            if (channels == pbChannels) {
                                val count = got * channels
                                for (i in 0 until count) {
                                    monitorBuf[i] = sampleBuf[i] * MONITOR_THRU_GAIN
                                }
                            } else {
                                for (f in 0 until got) {
                                    for (c in 0 until pbChannels) {
                                        val srcCh = if (c < channels) c else (channels - 1)
                                        monitorBuf[f * pbChannels + c] =
                                            sampleBuf[f * channels + srcCh] * MONITOR_THRU_GAIN
                                    }
                                }
                            }
                            session.writePlaybackSamples(monitorBuf, got)
                        }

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
                                finalizeWavWriter(
                                    writer = writer,
                                    format = activeWavFormat,
                                    autoCompleted = completed,
                                    writeError = writeErr,
                                )
                            }
                        }

                        if (got < pollMaxFrames) break
                    }

                    // Handle user tapping Stop Rec during silence (when no frames arrived)
                    val activeWriter = wavWriter
                    if (activeWriter != null && !recordingRequested.get()) {
                        wavWriter = null
                        finalizeWavWriter(activeWriter, activeWavFormat, autoCompleted = false)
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
                                updateTelemetryUi(stats, info, measuredFramesPerSec)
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
                            "USB device disconnected — session stopped cleanly."
                        } else {
                            "USB audio stream ended (lastErr=${stats.lastErrorCode})."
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
                        finalizeWavWriter(dangling, activeWavFormat, autoCompleted = false)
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
        info: com.tonex.uac2.Uac2CaptureStartResult,
        measuredFramesPerSec: Double,
    ) {
        val rateStr = if (measuredFramesPerSec > 0.0) {
            String.format(Locale.US, "%,.0f", measuredFramesPerSec)
        } else {
            "--"
        }
        val inRingPct = if (info.ringCapacityFrames > 0) {
            (stats.ringAvailableFrames * 100) / info.ringCapacityFrames
        } else {
            0
        }
        val inLine = String.format(
            Locale.US,
            "IN: %s fps | Frames: %,d | XRUNs: %d | PktErr: %d | Ring: %d%%",
            rateStr,
            stats.totalFramesCaptured,
            stats.ringOverruns,
            stats.totalPacketErrors,
            inRingPct,
        )
        val outLine = if (stats.playbackEnabled) {
            val outRingPct = if (info.playbackRingCapacityFrames > 0) {
                (stats.playbackRingAvailable * 100) / info.playbackRingCapacityFrames
            } else {
                0
            }
            val fbStr = if (stats.feedbackRateHz > 0.0) {
                String.format(Locale.US, "%,.2f Hz", stats.feedbackRateHz)
            } else {
                "-- Hz"
            }
            String.format(
                Locale.US,
                "OUT: %,d f | Underrun: %d | OutRing: %d%% | FB: %s (%d) | URBs: %d",
                stats.playbackFramesWritten,
                stats.playbackUnderruns,
                outRingPct,
                fbStr,
                stats.feedbackPacketsOk,
                stats.inFlightUrbs,
            )
        } else {
            String.format(
                Locale.US,
                "Pkts OK: %,d | Empty: %,d | UrbErr: %d | URBs: %d (capture-only)",
                stats.totalPacketsOk,
                stats.totalPacketsEmpty,
                stats.totalTransferErrors,
                stats.inFlightUrbs,
            )
        }
        binding.tvTelemetry.text = "$inLine\n$outLine"
    }

    // -------------------------------------------------------------------------
    // Zero-Unplug Playback: Userspace USB ISO OUT (WAV & 440 Hz Tone) + Phone Speaker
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

    private fun toggleTestTone() {
        if (playbackMode == PlaybackMode.USB_TONE) {
            stopAllPlayback()
            return
        }
        val session = activeSession?.takeIf { it.isOpen && it.isPlaybackEnabled } ?: return

        val previousPlayback = stopAllPlaybackInternal()
        disableMonitorThruForGenerator()
        playbackMode = PlaybackMode.USB_TONE
        binding.tvWavStatus.text = "Streaming 440 Hz (-12 dBFS) stereo tone -> TONEX Plug (EP ${session.streamInfo.playbackEndpointAddress})..."
        updateCaptureButtons()

        var launched: Job? = null
        launched = lifecycleScope.launch(start = CoroutineStart.LAZY) {
            try {
                previousPlayback?.join()
                streamTestToneToUsb(session)
            } catch (_: CancellationException) {
                // Normal user stop
            } catch (t: Throwable) {
                Log.e(TAG, "440 Hz test tone error", t)
                if (!isDestroyed && !isFinishing) {
                    Toast.makeText(this@MainActivity, "Tone error: ${t.message}", Toast.LENGTH_LONG).show()
                }
            } finally {
                withContext(NonCancellable + Dispatchers.Main) {
                    if (playbackJob === launched) {
                        playbackJob = null
                        if (playbackMode == PlaybackMode.USB_TONE) {
                            playbackMode = PlaybackMode.NONE
                            binding.tvWavStatus.text = "440 Hz tone stopped."
                        }
                        if (!isDestroyed && !isFinishing) {
                            updateCaptureButtons()
                        }
                    }
                }
            }
        }
        playbackJob = launched
        launched.start()
    }

    private suspend fun streamTestToneToUsb(session: Uac2CaptureSession) = withContext(Dispatchers.IO) {
        val sampleRate = max(8000, session.sampleRateHz)
        val channels = max(1, session.playbackChannels)
        val chunkFrames = PLAYBACK_CHUNK_FRAMES
        val buf = FloatArray(chunkFrames * channels)
        val statsScratch = LongArray(Uac2CaptureStats.STATS_ARRAY_SIZE)
        val phaseStep = 2.0 * PI * TEST_TONE_FREQ_HZ / sampleRate.toDouble()
        val fadeInFrames = max(1, sampleRate / 100) // 10 ms smooth ramp-in

        var phase = 0.0
        var totalGenerated = 0L

        try {
            while (isActive && session.isOpen) {
                val stats = session.getStats(statsScratch)
                if (stats != null && (stats.disconnected || !stats.running)) break

                val queued = stats?.playbackRingAvailable ?: 0
                if (queued >= PLAYBACK_TARGET_CUSHION_FRAMES) {
                    delay(PLAYBACK_FEED_POLL_MS)
                    continue
                }

                for (f in 0 until chunkFrames) {
                    val env = if (totalGenerated < fadeInFrames) {
                        totalGenerated.toFloat() / fadeInFrames.toFloat()
                    } else {
                        1.0f
                    }
                    val sample = (sin(phase) * TEST_TONE_AMPLITUDE).toFloat() * env
                    phase += phaseStep
                    if (phase >= 2.0 * PI) {
                        phase -= 2.0 * PI
                    }
                    val base = f * channels
                    for (c in 0 until channels) {
                        buf[base + c] = sample
                    }
                    totalGenerated++
                }

                if (!pushAllFrames(session, buf, chunkFrames)) {
                    break
                }
            }
        } finally {
            session.finishPlayback()
        }
    }

    private fun toggleWavPlayback() {
        if (isWavPlaying()) {
            stopAllPlayback()
            return
        }
        val wavFile = lastWavFile?.takeIf { it.exists() && it.length() > 44L } ?: return

        val session = activeSession?.takeIf { it.isOpen && it.isPlaybackEnabled }
        val forcePhoneSpeaker = binding.swPhoneSpeaker.isChecked

        if (session != null && !forcePhoneSpeaker) {
            startUsbWavPlayback(session, wavFile)
        } else {
            startPhoneSpeakerWavPlayback(wavFile)
        }
    }

    private fun startUsbWavPlayback(session: Uac2CaptureSession, wavFile: File) {
        val previousPlayback = stopAllPlaybackInternal()
        disableMonitorThruForGenerator()
        currentlyPlayingWavFile = wavFile
        playbackMode = PlaybackMode.USB_WAV
        binding.tvWavStatus.text =
            "Playing ${wavFile.name} -> TONEX Plug (USB ISO OUT ${session.streamInfo.playbackEndpointAddress})..."
        updateCaptureButtons()

        var launched: Job? = null
        launched = lifecycleScope.launch(start = CoroutineStart.LAZY) {
            var completedNaturally = false
            try {
                previousPlayback?.join()
                completedNaturally = streamWavFileToUsb(session, wavFile)
            } catch (_: CancellationException) {
                // Normal user stop
            } catch (t: Throwable) {
                Log.e(TAG, "USB WAV playback failed for ${wavFile.name}", t)
                if (!isDestroyed && !isFinishing) {
                    binding.tvWavStatus.text = "USB WAV playback failed: ${t.message}"
                    Toast.makeText(this@MainActivity, "USB playback failed: ${t.message}", Toast.LENGTH_LONG).show()
                }
            } finally {
                withContext(NonCancellable + Dispatchers.Main) {
                    if (playbackJob === launched) {
                        playbackJob = null
                        currentlyPlayingWavFile = null
                        if (playbackMode == PlaybackMode.USB_WAV) {
                            playbackMode = PlaybackMode.NONE
                            if (completedNaturally && !isDestroyed && !isFinishing) {
                                binding.tvWavStatus.text = "Finished playing ${wavFile.name} -> TONEX Plug."
                            }
                        }
                        if (!isDestroyed && !isFinishing) {
                            updateCaptureButtons()
                        }
                    }
                }
            }
        }
        playbackJob = launched
        launched.start()
    }

    private suspend fun streamWavFileToUsb(
        session: Uac2CaptureSession,
        wavFile: File,
    ): Boolean = withContext(Dispatchers.IO) {
        val targetChannels = max(1, session.playbackChannels)
        val chunkFrames = PLAYBACK_CHUNK_FRAMES
        val buf = FloatArray(chunkFrames * targetChannels)
        val statsScratch = LongArray(Uac2CaptureStats.STATS_ARRAY_SIZE)
        var finishedCleanly = false

        try {
            WavFileReader(wavFile).use { reader ->
                if (reader.sampleRateHz != session.sampleRateHz) {
                    Log.w(
                        TAG,
                        "WAV sample rate ${reader.sampleRateHz} Hz differs from session ${session.sampleRateHz} Hz",
                    )
                }

                while (isActive && session.isOpen) {
                    val stats = session.getStats(statsScratch)
                    if (stats != null && (stats.disconnected || !stats.running)) break

                    val queued = stats?.playbackRingAvailable ?: 0
                    if (queued >= PLAYBACK_TARGET_CUSHION_FRAMES) {
                        delay(PLAYBACK_FEED_POLL_MS)
                        continue
                    }

                    val read = reader.readFloatInterleaved(
                        outInterleaved = buf,
                        maxFrames = chunkFrames,
                        targetChannels = targetChannels,
                    )
                    if (read <= 0) {
                        if (loopWavEnabled.get() && reader.totalFrames > 0L) {
                            reader.rewind()
                            continue
                        }
                        finishedCleanly = true
                        break
                    }

                    if (!pushAllFrames(session, buf, read)) {
                        break
                    }
                }
            }

            if (finishedCleanly) {
                session.finishPlayback()
                // Wait briefly for remaining queued frames to play out before flipping button back
                while (isActive && session.isOpen) {
                    val stats = session.getStats(statsScratch) ?: break
                    if (stats.disconnected || !stats.running || stats.playbackRingAvailable <= 0) {
                        break
                    }
                    delay(PLAYBACK_FEED_POLL_MS)
                }
            }
        } finally {
            session.finishPlayback()
        }
        finishedCleanly
    }

    private suspend fun pushAllFrames(
        session: Uac2CaptureSession,
        buffer: FloatArray,
        frameCount: Int,
    ): Boolean {
        if (!session.isPlaybackEnabled || session.playbackChannels <= 0) return false
        val channels = session.playbackChannels
        var framesSent = 0
        while (framesSent < frameCount && session.isOpen && currentCoroutineContext().isActive) {
            val wrote = session.writePlaybackSamples(
                inInterleaved = buffer,
                numFrames = frameCount - framesSent,
                offsetFloats = framesSent * channels,
            )
            if (wrote < 0) return false
            if (wrote == 0) {
                delay(4L)
                continue
            }
            framesSent += wrote
        }
        return framesSent == frameCount
    }

    private fun findBuiltInSpeaker(): AudioDeviceInfo? {
        val audioManager = getSystemService(AudioManager::class.java) ?: return null
        val outputs = audioManager.getDevices(AudioManager.GET_DEVICES_OUTPUTS)
        return outputs.firstOrNull { it.type == AudioDeviceInfo.TYPE_BUILTIN_SPEAKER }
            ?: outputs.firstOrNull { it.type == AudioDeviceInfo.TYPE_BUILTIN_EARPIECE }
    }

    private fun startPhoneSpeakerWavPlayback(wavFile: File) {
        stopAllPlayback()
        val speaker = findBuiltInSpeaker()

        // Peek WAV bit depth: Android MediaPlayer handles 16-bit PCM WAV universally on API 28+
        // (where MediaPlayer.setPreferredDevice exists). On API 26-27 or for 24/32-bit WAVs,
        // use AudioTrack (ENCODING_PCM_FLOAT + setPreferredDevice, API 23+) so built-in speaker
        // routing works reliably without unplugging USB across minSdk 26..targetSdk 35.
        val wavBits = runCatching {
            WavFileReader(wavFile).use { it.bitsPerSample }
        }.getOrDefault(16)

        val canRouteMediaPlayer = speaker == null || Build.VERSION.SDK_INT >= Build.VERSION_CODES.P
        if (wavBits == 16 && canRouteMediaPlayer) {
            if (tryStartMediaPlayerOnSpeaker(wavFile, speaker)) {
                return
            }
        }
        startAudioTrackOnSpeaker(wavFile, speaker)
    }

    private fun tryStartMediaPlayerOnSpeaker(
        wavFile: File,
        speaker: AudioDeviceInfo?,
    ): Boolean {
        var player: MediaPlayer? = null
        return try {
            player = MediaPlayer().apply {
                setAudioAttributes(
                    AudioAttributes.Builder()
                        .setUsage(AudioAttributes.USAGE_MEDIA)
                        .setContentType(AudioAttributes.CONTENT_TYPE_MUSIC)
                        .build()
                )
                setDataSource(wavFile.absolutePath)
                isLooping = loopWavEnabled.get()
                if (speaker != null && Build.VERSION.SDK_INT >= Build.VERSION_CODES.P) {
                    setPreferredDevice(speaker)
                }
                setOnCompletionListener { mp ->
                    runOnUiThread {
                        if (mediaPlayer === mp && playbackMode == PlaybackMode.SPEAKER_MEDIA_PLAYER) {
                            stopAllPlayback()
                            if (!isDestroyed && !isFinishing) {
                                binding.tvWavStatus.text = "Finished playing ${wavFile.name} -> Phone Speaker."
                            }
                        }
                    }
                }
                setOnErrorListener { mp, what, extra ->
                    Log.e(TAG, "MediaPlayer error what=$what extra=$extra")
                    runOnUiThread {
                        if (mediaPlayer === mp) {
                            if (!isDestroyed && !isFinishing) {
                                Toast.makeText(
                                    this@MainActivity,
                                    "Speaker playback error ($what/$extra)",
                                    Toast.LENGTH_LONG,
                                ).show()
                            }
                            stopAllPlayback()
                        }
                    }
                    true
                }
                prepare()
                if (speaker != null && Build.VERSION.SDK_INT >= Build.VERSION_CODES.P) {
                    setPreferredDevice(speaker)
                }
                start()
            }
            mediaPlayer = player
            currentlyPlayingWavFile = wavFile
            playbackMode = PlaybackMode.SPEAKER_MEDIA_PLAYER
            val routeLabel = speaker?.productName?.toString()?.ifBlank { "Built-in Speaker" } ?: "Phone Speaker"
            binding.tvWavStatus.text = "Playing ${wavFile.name} -> $routeLabel (MediaPlayer, no unplug)..."
            updateCaptureButtons()
            true
        } catch (t: Throwable) {
            Log.w(TAG, "MediaPlayer failed for ${wavFile.name}, falling back to AudioTrack", t)
            runCatching { player?.release() }
            false
        }
    }

    private fun startAudioTrackOnSpeaker(
        wavFile: File,
        speaker: AudioDeviceInfo?,
    ) {
        val previousPlayback = stopAllPlaybackInternal()
        currentlyPlayingWavFile = wavFile
        playbackMode = PlaybackMode.SPEAKER_AUDIO_TRACK
        val routeLabel = speaker?.productName?.toString()?.ifBlank { "Built-in Speaker" } ?: "Phone Speaker"
        binding.tvWavStatus.text = "Playing ${wavFile.name} -> $routeLabel (AudioTrack, no unplug)..."
        updateCaptureButtons()

        var launched: Job? = null
        launched = lifecycleScope.launch(start = CoroutineStart.LAZY) {
            var completedNaturally = false
            try {
                previousPlayback?.join()
                completedNaturally = streamWavFileToSpeakerTrack(wavFile, speaker)
            } catch (_: CancellationException) {
                // Normal stop
            } catch (t: Throwable) {
                Log.e(TAG, "AudioTrack speaker playback failed", t)
                if (!isDestroyed && !isFinishing) {
                    binding.tvWavStatus.text = "Speaker playback failed: ${t.message}"
                    Toast.makeText(this@MainActivity, "Speaker playback failed: ${t.message}", Toast.LENGTH_LONG).show()
                }
            } finally {
                withContext(NonCancellable + Dispatchers.Main) {
                    if (playbackJob === launched) {
                        playbackJob = null
                        currentlyPlayingWavFile = null
                        if (playbackMode == PlaybackMode.SPEAKER_AUDIO_TRACK) {
                            playbackMode = PlaybackMode.NONE
                            if (completedNaturally && !isDestroyed && !isFinishing) {
                                binding.tvWavStatus.text = "Finished playing ${wavFile.name} -> Phone Speaker."
                            }
                        }
                        if (!isDestroyed && !isFinishing) {
                            updateCaptureButtons()
                        }
                    }
                }
            }
        }
        playbackJob = launched
        launched.start()
    }

    private suspend fun streamWavFileToSpeakerTrack(
        wavFile: File,
        speaker: AudioDeviceInfo?,
    ): Boolean = withContext(Dispatchers.IO) {
        var completed = false
        WavFileReader(wavFile).use { reader ->
            val outChannels = if (reader.channels <= 1) 1 else 2
            val frameBytes = outChannels * 4 // ENCODING_PCM_FLOAT
            val channelMask = if (outChannels == 1) {
                AudioFormat.CHANNEL_OUT_MONO
            } else {
                AudioFormat.CHANNEL_OUT_STEREO
            }
            val rawMinBuf = AudioTrack.getMinBufferSize(
                reader.sampleRateHz,
                channelMask,
                AudioFormat.ENCODING_PCM_FLOAT,
            ).coerceAtLeast(4096)
            val bufSizeBytes = ((rawMinBuf * 2 + frameBytes - 1) / frameBytes) * frameBytes

            val track = AudioTrack.Builder()
                .setAudioAttributes(
                    AudioAttributes.Builder()
                        .setUsage(AudioAttributes.USAGE_MEDIA)
                        .setContentType(AudioAttributes.CONTENT_TYPE_MUSIC)
                        .build()
                )
                .setAudioFormat(
                    AudioFormat.Builder()
                        .setSampleRate(reader.sampleRateHz)
                        .setChannelMask(channelMask)
                        .setEncoding(AudioFormat.ENCODING_PCM_FLOAT)
                        .build()
                )
                .setTransferMode(AudioTrack.MODE_STREAM)
                .setBufferSizeInBytes(bufSizeBytes)
                .build()

            var totalFramesWritten = 0L
            try {
                if (speaker != null) {
                    track.preferredDevice = speaker
                }
                track.play()

                val buf = FloatArray(PLAYBACK_CHUNK_FRAMES * outChannels)
                var writeFailed = false
                while (isActive && !writeFailed) {
                    val got = reader.readFloatInterleaved(
                        outInterleaved = buf,
                        maxFrames = PLAYBACK_CHUNK_FRAMES,
                        targetChannels = outChannels,
                    )
                    if (got <= 0) {
                        if (loopWavEnabled.get() && reader.totalFrames > 0L) {
                            reader.rewind()
                            continue
                        }
                        completed = true
                        break
                    }
                    val totalFloats = got * outChannels
                    var written = 0
                    while (written < totalFloats && isActive) {
                        val n = track.write(
                            buf,
                            written,
                            totalFloats - written,
                            AudioTrack.WRITE_BLOCKING,
                        )
                        if (n < 0) {
                            Log.w(TAG, "AudioTrack.write failed with code $n")
                            writeFailed = true
                            break
                        }
                        if (n == 0) break
                        written += n
                    }
                    totalFramesWritten += (written / outChannels).toLong()
                }

                // On natural EOF, let AudioTrack play out the remaining buffered tail before releasing.
                if (completed && isActive && totalFramesWritten > 0L) {
                    runCatching { track.stop() }
                    val bufferDurationMs = (bufSizeBytes.toLong() * 1000L) /
                        max(1L, reader.sampleRateHz.toLong() * frameBytes.toLong())
                    val drainDeadlineMs = SystemClock.elapsedRealtime() + bufferDurationMs + 150L
                    while (isActive && SystemClock.elapsedRealtime() < drainDeadlineMs) {
                        val head = track.playbackHeadPosition.toLong() and 0xFFFFFFFFL
                        if (head >= totalFramesWritten) break
                        delay(15L)
                    }
                }
            } finally {
                if (!completed) {
                    runCatching { track.pause() }
                    runCatching { track.flush() }
                }
                runCatching { track.stop() }
                runCatching { track.release() }
            }
        }
        completed
    }

    private fun disableMonitorThruForGenerator() {
        monitorThruEnabled.set(false)
        if (binding.swMonitorThru.isChecked) {
            binding.swMonitorThru.isChecked = false
        }
    }

    private fun stopAllPlaybackInternal(): Job? {
        val job = playbackJob
        playbackJob = null
        job?.cancel()

        val player = mediaPlayer
        mediaPlayer = null
        if (player != null) {
            runCatching {
                if (player.isPlaying) player.stop()
            }
            runCatching { player.release() }
        }

        if (playbackMode == PlaybackMode.USB_WAV || playbackMode == PlaybackMode.USB_TONE) {
            activeSession?.finishPlayback()
        }
        currentlyPlayingWavFile = null
        playbackMode = PlaybackMode.NONE
        return job
    }

    private fun stopAllPlayback() {
        stopAllPlaybackInternal()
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

    private fun pruneOldFiles(dir: File, keepCount: Int, protectedFile: File? = null) {
        val existing = dir.listFiles()?.sortedByDescending { it.lastModified() } ?: return
        existing.drop(keepCount).forEach { file ->
            if (protectedFile == null || file.absolutePath != protectedFile.absolutePath) {
                runCatching { file.delete() }
            }
        }
    }

    companion object {
        private const val TAG = "ToneXUac2Sample"
        private const val POLL_INTERVAL_MS = 18L
        private const val WAV_RECORD_SECONDS = 10
        private const val PEAK_DECAY_DB_PER_TICK = 0.8f
        private const val MONITOR_THRU_GAIN = 0.5f // -6 dB safety headroom
        private const val MONITOR_THRU_PREFILL_FRAMES = 1536 // ~35 ms @ 44.1 kHz jitter cushion
        private const val PLAYBACK_CHUNK_FRAMES = 512
        private const val PLAYBACK_TARGET_CUSHION_FRAMES = 4096 // ~93 ms @ 44.1 kHz
        private const val PLAYBACK_FEED_POLL_MS = 8L
        private const val TEST_TONE_FREQ_HZ = 440.0
        private const val TEST_TONE_AMPLITUDE = 0.25 // -12 dBFS
    }
}
