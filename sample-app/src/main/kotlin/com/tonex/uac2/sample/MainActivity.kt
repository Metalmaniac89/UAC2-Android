package com.tonex.uac2.sample

import android.Manifest
import android.content.ClipData
import android.content.ClipboardManager
import android.content.Context
import android.content.Intent
import android.content.pm.PackageManager
import android.hardware.usb.UsbDevice
import android.hardware.usb.UsbManager
import android.media.AudioAttributes
import android.media.AudioDeviceInfo
import android.media.AudioFormat
import android.media.AudioManager
import android.media.AudioTrack
import android.media.MediaPlayer
import android.net.Uri
import android.os.Build
import android.os.Bundle
import android.os.SystemClock
import android.util.Log
import android.view.View
import android.widget.AdapterView
import android.widget.ArrayAdapter
import android.widget.SeekBar
import android.widget.Toast
import androidx.activity.enableEdgeToEdge
import androidx.activity.result.contract.ActivityResultContracts
import androidx.appcompat.app.AppCompatActivity
import androidx.core.content.ContextCompat
import androidx.core.content.FileProvider
import androidx.core.content.IntentCompat
import androidx.core.view.ViewCompat
import androidx.core.view.WindowInsetsCompat
import androidx.lifecycle.lifecycleScope
import com.tonex.uac2.AudioOutputDeviceHelper
import com.tonex.uac2.BackingTrackLoader
import com.tonex.uac2.MonitorOutputDevice
import com.tonex.uac2.NativeUac2Bridge
import com.tonex.uac2.StereoAudioLevels
import com.tonex.uac2.TonexUac2Client
import com.tonex.uac2.Uac2CaptureConfig
import com.tonex.uac2.Uac2CaptureStartResult
import com.tonex.uac2.Uac2CaptureStats
import com.tonex.uac2.Uac2DeviceInfo
import com.tonex.uac2.Uac2HardwareMixerInfo
import com.tonex.uac2.Uac2MixerChannelInfo
import com.tonex.uac2.Uac2ProbeReport
import com.tonex.uac2.Uac2SessionState
import com.tonex.uac2.WavFileReader
import com.tonex.uac2.WavFormat
import com.tonex.uac2.sample.databinding.ActivityMainBinding
import kotlinx.coroutines.CancellationException
import kotlinx.coroutines.Dispatchers
import kotlinx.coroutines.Job
import kotlinx.coroutines.NonCancellable
import kotlinx.coroutines.delay
import kotlinx.coroutines.flow.collectLatest
import kotlinx.coroutines.isActive
import kotlinx.coroutines.launch
import kotlinx.coroutines.withContext
import java.io.File
import java.text.SimpleDateFormat
import java.util.Date
import java.util.Locale
import kotlin.math.max
import kotlin.math.roundToInt

class MainActivity : AppCompatActivity() {

    private lateinit var binding: ActivityMainBinding
    private lateinit var client: TonexUac2Client

    private var selectedDevice: Uac2DeviceInfo? = null
    private var lastReport: Uac2ProbeReport? = null
    private var probeInProgress = false

    private var monitorOutputs: List<MonitorOutputDevice> = listOf(MonitorOutputDevice.OFF)
    private var selectedMonitorOutput: MonitorOutputDevice = MonitorOutputDevice.OFF
    private var appliedMonitorDeviceId: Int = MonitorOutputDevice.OFF_DEVICE_ID
    private var monitorSwitchInFlight = false
    private var suppressMixerCallbacks = false
    private var suppressMonitorThruCallback = false
    private var isDraggingCaptureVol = false
    private var isDraggingPlaybackVol = false
    private var lastCaptureVolPushMs = 0L
    private var lastPlaybackVolPushMs = 0L
    private var lastCaptureVolSentDb = Float.NaN
    private var lastPlaybackVolSentDb = Float.NaN
    private var lastMixerInfo: Uac2HardwareMixerInfo? = null

    private var stagedBackingTrack: BackingTrackLoader.StagedTrack? = null
    private var lastWavFile: File? = null
    @Volatile
    private var loopPlaybackEnabled = false

    private var speakerPlaybackJob: Job? = null
    private var speakerMediaPlayer: MediaPlayer? = null

    private val notificationPermissionLauncher = registerForActivityResult(
        ActivityResultContracts.RequestPermission(),
    ) { granted ->
        Log.i(TAG, "POST_NOTIFICATIONS runtime permission granted=$granted")
    }

    private val backingTrackPickerLauncher = registerForActivityResult(
        ActivityResultContracts.OpenDocument(),
    ) { uri: Uri? ->
        if (uri != null) {
            onBackingTrackPicked(uri)
        }
    }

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

        client = TonexUac2Client(applicationContext)

        val libusbVersion = runCatching { NativeUac2Bridge.getLibusbVersion() }
            .getOrElse { "LOAD ERROR: ${it.message}" }
        binding.tvLibusbVersion.text = "Native libusb: $libusbVersion (Milestone 3 ASRC + SDK)"

        wireButtonsAndControls()
        observeClientFlows()

        refreshMonitorOutputs()
        restoreLatestRecordedWav()
        client.refreshDevices()
        preferredDeviceFromIntent(intent)?.let { selectPreferredDevice(it) }
        updateUiButtons()
    }

    override fun onStart() {
        super.onStart()
        loopPlaybackEnabled = binding.swLoopWav.isChecked
        client.setLoopPlayback(loopPlaybackEnabled)
        client.setMixBackingTrackIntoRecording(binding.swMixBackingIntoWav.isChecked)
    }

    override fun onNewIntent(intent: Intent) {
        super.onNewIntent(intent)
        setIntent(intent)
        client.refreshDevices()
        preferredDeviceFromIntent(intent)?.let { selectPreferredDevice(it) }
    }

    override fun onDestroy() {
        stopSpeakerPlayback()
        client.close()
        super.onDestroy()
    }

    private fun wireButtonsAndControls() {
        binding.btnScan.setOnClickListener {
            client.refreshDevices()
            refreshMonitorOutputs()
        }
        binding.btnProbe.setOnClickListener { runProbeFlow() }
        binding.btnCopyJson.setOnClickListener { copyJsonToClipboard() }
        binding.btnShareReport.setOnClickListener { shareJsonReport() }

        binding.btnToggleCapture.setOnClickListener { toggleFullDuplexFlow() }
        binding.btnRecordWav.setOnClickListener { toggleWavRecording() }

        // Live Monitor Output selector + gain
        binding.btnRefreshOutputs.setOnClickListener { refreshMonitorOutputs() }
        binding.spMonitorOutput.onItemSelectedListener = object : AdapterView.OnItemSelectedListener {
            override fun onItemSelected(parent: AdapterView<*>?, view: View?, position: Int, id: Long) {
                val target = monitorOutputs.getOrNull(position) ?: MonitorOutputDevice.OFF
                val changed = target.deviceId != selectedMonitorOutput.deviceId
                selectedMonitorOutput = target
                if (changed || target.deviceId != appliedMonitorDeviceId) {
                    applyMonitorSelectionIfStreaming(force = false)
                }
            }

            override fun onNothingSelected(parent: AdapterView<*>?) = Unit
        }
        binding.sbMonitorGain.setOnSeekBarChangeListener(object : SeekBar.OnSeekBarChangeListener {
            override fun onProgressChanged(seekBar: SeekBar?, progress: Int, fromUser: Boolean) {
                binding.tvMonitorGain.text = "$progress%"
                client.setMonitorGain(progress / 100.0f)
            }

            override fun onStartTrackingTouch(seekBar: SeekBar?) = Unit
            override fun onStopTrackingTouch(seekBar: SeekBar?) = Unit
        })

        // Hardware Mixer (FU 2 Capture & FU 5 Playback)
        binding.swCaptureMute.setOnCheckedChangeListener { _, isChecked ->
            if (suppressMixerCallbacks) return@setOnCheckedChangeListener
            lifecycleScope.launch {
                val ok = client.setCaptureMute(isChecked)
                if (!ok && !isDestroyed && !isFinishing) {
                    renderHardwareMixer(lastMixerInfo)
                    Toast.makeText(this@MainActivity, "Capture mute not supported by device", Toast.LENGTH_SHORT).show()
                }
            }
        }
        binding.swPlaybackMute.setOnCheckedChangeListener { _, isChecked ->
            if (suppressMixerCallbacks) return@setOnCheckedChangeListener
            lifecycleScope.launch {
                val ok = client.setPlaybackMute(isChecked)
                if (!ok && !isDestroyed && !isFinishing) {
                    renderHardwareMixer(lastMixerInfo)
                    Toast.makeText(this@MainActivity, "Playback mute not supported by device", Toast.LENGTH_SHORT).show()
                }
            }
        }
        binding.sbCaptureVolume.setOnSeekBarChangeListener(object : SeekBar.OnSeekBarChangeListener {
            override fun onProgressChanged(seekBar: SeekBar?, progress: Int, fromUser: Boolean) {
                if (!fromUser || suppressMixerCallbacks) return
                val ch = lastMixerInfo?.capture ?: return
                val db = progressToDb(progress, ch)
                binding.tvCaptureVolLabel.text = formatMixerLabel("Capture", ch, db)
                val now = SystemClock.elapsedRealtime()
                if (now - lastCaptureVolPushMs >= MIXER_DRAG_THROTTLE_MS && db != lastCaptureVolSentDb) {
                    lastCaptureVolPushMs = now
                    lastCaptureVolSentDb = db
                    lifecycleScope.launch { client.setCaptureVolumeDb(db) }
                }
            }

            override fun onStartTrackingTouch(seekBar: SeekBar?) {
                isDraggingCaptureVol = true
                lastCaptureVolSentDb = Float.NaN
            }

            override fun onStopTrackingTouch(seekBar: SeekBar?) {
                isDraggingCaptureVol = false
                val ch = lastMixerInfo?.capture ?: return
                val db = progressToDb(seekBar?.progress ?: binding.sbCaptureVolume.progress, ch)
                binding.tvCaptureVolLabel.text = formatMixerLabel("Capture", ch, db)
                lastCaptureVolSentDb = db
                lifecycleScope.launch { client.setCaptureVolumeDb(db) }
            }
        })
        binding.sbPlaybackVolume.setOnSeekBarChangeListener(object : SeekBar.OnSeekBarChangeListener {
            override fun onProgressChanged(seekBar: SeekBar?, progress: Int, fromUser: Boolean) {
                if (!fromUser || suppressMixerCallbacks) return
                val ch = lastMixerInfo?.playback ?: return
                val db = progressToDb(progress, ch)
                binding.tvPlaybackVolLabel.text = formatMixerLabel("Playback", ch, db)
                val now = SystemClock.elapsedRealtime()
                if (now - lastPlaybackVolPushMs >= MIXER_DRAG_THROTTLE_MS && db != lastPlaybackVolSentDb) {
                    lastPlaybackVolPushMs = now
                    lastPlaybackVolSentDb = db
                    lifecycleScope.launch { client.setPlaybackVolumeDb(db) }
                }
            }

            override fun onStartTrackingTouch(seekBar: SeekBar?) {
                isDraggingPlaybackVol = true
                lastPlaybackVolSentDb = Float.NaN
            }

            override fun onStopTrackingTouch(seekBar: SeekBar?) {
                isDraggingPlaybackVol = false
                val ch = lastMixerInfo?.playback ?: return
                val db = progressToDb(seekBar?.progress ?: binding.sbPlaybackVolume.progress, ch)
                binding.tvPlaybackVolLabel.text = formatMixerLabel("Playback", ch, db)
                lastPlaybackVolSentDb = db
                lifecycleScope.launch { client.setPlaybackVolumeDb(db) }
            }
        })

        // Backing track picker & playback controls
        binding.btnLoadBackingTrack.setOnClickListener {
            backingTrackPickerLauncher.launch(arrayOf("audio/*"))
        }
        binding.btnPlayBackingTrack.setOnClickListener { toggleBackingTrackPlayback() }
        binding.btnPlayWav.setOnClickListener { toggleLastWavPlayback() }
        binding.btnTestTone.setOnClickListener { toggleTestTone() }
        binding.btnShareWav.setOnClickListener { shareLastWav() }

        binding.swLoopWav.setOnCheckedChangeListener { _, isChecked ->
            loopPlaybackEnabled = isChecked
            client.setLoopPlayback(isChecked)
            speakerMediaPlayer?.let { mp -> runCatching { mp.isLooping = isChecked } }
        }
        binding.swMonitorThru.setOnCheckedChangeListener { _, isChecked ->
            if (suppressMonitorThruCallback) return@setOnCheckedChangeListener
            client.setMonitorThruEnabled(isChecked)
        }
        binding.swMixBackingIntoWav.setOnCheckedChangeListener { _, isChecked ->
            client.setMixBackingTrackIntoRecording(isChecked)
        }
    }

    private fun observeClientFlows() {
        lifecycleScope.launch {
            client.attachedDevices.collectLatest { devices ->
                val prevId = selectedDevice?.deviceId
                selectedDevice = devices.firstOrNull { it.deviceId == prevId } ?: devices.firstOrNull()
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
                updateUiButtons()
            }
        }

        lifecycleScope.launch {
            client.sessionState.collectLatest { state ->
                when (state) {
                    is Uac2SessionState.Idle -> {
                        appliedMonitorDeviceId = MonitorOutputDevice.OFF_DEVICE_ID
                        monitorSwitchInFlight = false
                        binding.tvCaptureFormat.text = getString(R.string.capture_idle)
                        binding.tvMonitorStatus.text = getString(R.string.monitor_idle)
                        resetMetersUi()
                    }
                    is Uac2SessionState.PermissionPending -> {
                        binding.tvCaptureFormat.text =
                            "Requesting Android USB permission for ${state.deviceName}..."
                    }
                    is Uac2SessionState.Starting -> {
                        binding.tvCaptureFormat.text =
                            "Starting native UAC2 full-duplex stream on ${state.deviceName}..."
                    }
                    is Uac2SessionState.Streaming -> {
                        val info = state.streamInfo
                        val modeTag = if (info.playbackEnabled) "FULL-DUPLEX" else "CAPTURE-ONLY"
                        binding.tvCaptureFormat.text =
                            "$modeTag (FGS active): ${info.formatSummary()}" +
                                if (info.hasClockValid) " | clockValid=${info.clockValid}" else ""
                        if (!selectedMonitorOutput.isOff) {
                            applyMonitorSelectionIfStreaming(force = true)
                        } else {
                            appliedMonitorDeviceId = MonitorOutputDevice.OFF_DEVICE_ID
                        }
                    }
                    is Uac2SessionState.Error -> {
                        appliedMonitorDeviceId = MonitorOutputDevice.OFF_DEVICE_ID
                        monitorSwitchInFlight = false
                        binding.tvCaptureFormat.text = "Error: ${state.reason}"
                        Toast.makeText(this@MainActivity, state.reason, Toast.LENGTH_LONG).show()
                    }
                }
                updateUiButtons()
            }
        }

        lifecycleScope.launch {
            client.audioLevels.collectLatest { levels ->
                updateMetersUi(
                    levels.leftRmsDb,
                    levels.leftPeakDb,
                    levels.rightRmsDb,
                    levels.rightPeakDb,
                )
            }
        }

        lifecycleScope.launch {
            client.telemetry.collectLatest { stats ->
                val state = client.sessionState.value
                val info = (state as? Uac2SessionState.Streaming)?.streamInfo
                if (info != null) {
                    updateTelemetryUi(stats, info, client.measuredFramesPerSec.value)
                    updateMonitorTelemetryUi(stats)
                }
            }
        }

        lifecycleScope.launch {
            client.hardwareMixer.collectLatest { mixer ->
                lastMixerInfo = mixer
                renderHardwareMixer(mixer)
            }
        }

        lifecycleScope.launch {
            client.monitorThruActive.collectLatest { active ->
                if (binding.swMonitorThru.isChecked != active) {
                    suppressMonitorThruCallback = true
                    binding.swMonitorThru.isChecked = active
                    suppressMonitorThruCallback = false
                }
            }
        }

        lifecycleScope.launch {
            client.recordingStatus.collectLatest { rec ->
                if (rec.lastCompletedFile != null) {
                    lastWavFile = rec.lastCompletedFile
                }
                if (rec.lastSummary.isNotBlank()) {
                    binding.tvWavStatus.text = rec.lastSummary
                }
                binding.btnRecordWav.text = if (rec.active) {
                    String.format(Locale.US, "Stop Rec (%.1fs)", rec.elapsedSeconds)
                } else {
                    getString(R.string.record_10s_wav)
                }
                updateUiButtons()
            }
        }

        lifecycleScope.launch {
            client.playbackStatus.collectLatest { pb ->
                when {
                    pb.active && pb.kind == TonexUac2Client.PlaybackKind.RECORDED_WAV -> {
                        binding.tvWavStatus.text =
                            "Playing → TONEX Plug: ${pb.label}" + if (pb.looping) " [LOOP]" else ""
                    }
                    pb.active -> {
                        binding.tvBackingTrackStatus.text =
                            "Playing → TONEX Plug: ${pb.label}" + if (pb.looping) " [LOOP]" else ""
                    }
                    stagedBackingTrack != null -> {
                        binding.tvBackingTrackStatus.text =
                            "Loaded track: ${stagedBackingTrack!!.displayName} (ready to jam)"
                    }
                }
                updateUiButtons()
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

    private fun selectPreferredDevice(preferred: UsbDevice) {
        val match = client.attachedDevices.value.firstOrNull { it.deviceId == preferred.deviceId }
        if (match != null) {
            selectedDevice = match
            updateUiButtons()
        }
    }

    private fun ensureNotificationPermissionIfNeeded() {
        if (Build.VERSION.SDK_INT >= Build.VERSION_CODES.TIRAMISU) {
            val granted = ContextCompat.checkSelfPermission(
                this,
                Manifest.permission.POST_NOTIFICATIONS,
            ) == PackageManager.PERMISSION_GRANTED
            if (!granted) {
                notificationPermissionLauncher.launch(Manifest.permission.POST_NOTIFICATIONS)
            }
        }
    }

    private fun toggleFullDuplexFlow() {
        if (probeInProgress) return
        val cur = client.sessionState.value
        if (cur is Uac2SessionState.Streaming || cur is Uac2SessionState.Starting || cur is Uac2SessionState.PermissionPending) {
            lifecycleScope.launch {
                client.stop("Stopped by user.")
            }
            return
        }

        val target = selectedDevice ?: client.refreshDevices().firstOrNull() ?: return
        ensureNotificationPermissionIfNeeded()
        stopSpeakerPlayback()
        lifecycleScope.launch {
            client.startFullDuplex(
                device = target,
                config = Uac2CaptureConfig(
                    requestedSampleRateHz = 44100,
                    numUrbs = 12,
                    packetsPerUrb = 0,
                    ringCapacityFrames = 16384,
                    enablePlayback = true,
                    playbackRingCapacityFrames = 16384,
                ),
                enableForegroundService = true,
            )
        }
    }

    private fun toggleWavRecording() {
        val state = client.sessionState.value as? Uac2SessionState.Streaming ?: return
        lifecycleScope.launch {
            if (client.recordingStatus.value.active) {
                client.stopRecording()
            } else {
                val dir = File(filesDir, "recordings").apply { mkdirs() }
                pruneOldFiles(dir, keepCount = 9)
                val fmt = if (binding.swWav24Bit.isChecked) WavFormat.PCM_24 else WavFormat.PCM_16
                val stamp = SimpleDateFormat("yyyyMMdd-HHmmss-SSS", Locale.US).format(Date())
                val outFile = File(dir, "tonex-uac2-${state.streamInfo.sampleRateHz}hz-${fmt.bitsPerSample}b-$stamp.wav")
                binding.tvWavStatus.text = "Recording stereo ${fmt.bitsPerSample}-bit PCM WAV..."
                client.startRecording(outFile, fmt, maxDurationSeconds = null)
            }
        }
    }

    // -------------------------------------------------------------------------
    // Live Cross-Clock Monitor (ASRC + Pure NDK AAudio)
    // -------------------------------------------------------------------------

    private fun refreshMonitorOutputs() {
        val prevId = selectedMonitorOutput.deviceId
        monitorOutputs = AudioOutputDeviceHelper.listMonitorOutputs(this)
        val adapter = ArrayAdapter(
            this,
            android.R.layout.simple_spinner_dropdown_item,
            monitorOutputs,
        )
        binding.spMonitorOutput.adapter = adapter
        val idx = monitorOutputs.indexOfFirst { it.deviceId == prevId }.takeIf { it >= 0 } ?: 0
        selectedMonitorOutput = monitorOutputs[idx]
        binding.spMonitorOutput.setSelection(idx, false)
        // If previously active monitor device vanished while streaming, turn monitor off cleanly.
        if (selectedMonitorOutput.deviceId != appliedMonitorDeviceId &&
            client.sessionState.value is Uac2SessionState.Streaming
        ) {
            applyMonitorSelectionIfStreaming(force = false)
        }
    }

    private fun applyMonitorSelectionIfStreaming(force: Boolean) {
        if (client.sessionState.value !is Uac2SessionState.Streaming) return
        val target = selectedMonitorOutput
        if (!force && target.deviceId == appliedMonitorDeviceId) return
        val gain = binding.sbMonitorGain.progress / 100.0f
        monitorSwitchInFlight = true
        if (!target.isOff) {
            binding.tvMonitorStatus.text = "Monitor: Starting (${target.label})..."
        }
        lifecycleScope.launch {
            val ok = client.setMonitorOutput(target.deviceId, gain)
            if (isDestroyed || isFinishing) return@launch
            monitorSwitchInFlight = false
            if (ok) {
                appliedMonitorDeviceId = target.deviceId
                if (target.isOff) {
                    binding.tvMonitorStatus.text = "Monitor: OFF"
                }
            } else {
                appliedMonitorDeviceId = MonitorOutputDevice.OFF_DEVICE_ID
                if (!target.isOff) {
                    binding.tvMonitorStatus.text = "Monitor failed to open ${target.label}"
                    Toast.makeText(
                        this@MainActivity,
                        "Could not start AAudio monitor on ${target.label}",
                        Toast.LENGTH_SHORT,
                    ).show()
                }
            }
        }
    }

    private fun updateMonitorTelemetryUi(stats: Uac2CaptureStats) {
        if (monitorSwitchInFlight) return
        if (stats.monitorActive) {
            binding.tvMonitorStatus.text = String.format(
                Locale.US,
                "Monitor: ON (%s) • %d Hz • Underruns: %d • Est Latency: %.1f ms",
                selectedMonitorOutput.label,
                stats.monitorSampleRateHz,
                stats.monitorUnderruns,
                stats.monitorLatencyMs,
            )
        } else if (selectedMonitorOutput.isOff) {
            binding.tvMonitorStatus.text = "Monitor: OFF"
        } else {
            binding.tvMonitorStatus.text = "Monitor: OFF / disconnected (${selectedMonitorOutput.label})"
        }
    }

    // -------------------------------------------------------------------------
    // Hardware Mixer UI (FU 2 Capture & FU 5 Playback)
    // -------------------------------------------------------------------------

    private fun renderHardwareMixer(mixer: Uac2HardwareMixerInfo?) {
        suppressMixerCallbacks = true
        try {
            if (mixer == null || (!mixer.capture.available && !mixer.playback.available)) {
                binding.tvMixerStatus.text = getString(R.string.mixer_idle)
                binding.sbCaptureVolume.isEnabled = false
                binding.swCaptureMute.isEnabled = false
                binding.sbPlaybackVolume.isEnabled = false
                binding.swPlaybackMute.isEnabled = false
                binding.tvCaptureVolLabel.text = "Capture (FU 2): -- dB"
                binding.tvPlaybackVolLabel.text = "Playback (FU 5): -- dB"
                return
            }

            binding.tvMixerStatus.text = buildString {
                val capMode = if (mixer.capture.softwareFallback) "SW DSP" else "HW FU ${mixer.capture.featureUnitId}"
                val pbMode = if (mixer.playback.softwareFallback) "SW DSP" else "HW FU ${mixer.playback.featureUnitId}"
                append("Capture ($capMode): ")
                append(if (mixer.capture.hasValidRange) "[${fmtDb(mixer.capture.minDb)}..${fmtDb(mixer.capture.maxDb)} dB, step ${fmtDb(mixer.capture.resDb)}]" else "fixed")
                append(" | Playback ($pbMode): ")
                append(if (mixer.playback.hasValidRange) "[${fmtDb(mixer.playback.minDb)}..${fmtDb(mixer.playback.maxDb)} dB, step ${fmtDb(mixer.playback.resDb)}]" else "fixed")
            }

            bindMixerChannel(
                title = "Capture",
                ch = mixer.capture,
                label = binding.tvCaptureVolLabel,
                seekBar = binding.sbCaptureVolume,
                muteSwitch = binding.swCaptureMute,
                isDragging = isDraggingCaptureVol,
            )
            bindMixerChannel(
                title = "Playback",
                ch = mixer.playback,
                label = binding.tvPlaybackVolLabel,
                seekBar = binding.sbPlaybackVolume,
                muteSwitch = binding.swPlaybackMute,
                isDragging = isDraggingPlaybackVol,
            )
        } finally {
            suppressMixerCallbacks = false
        }
    }

    private fun bindMixerChannel(
        title: String,
        ch: Uac2MixerChannelInfo,
        label: android.widget.TextView,
        seekBar: SeekBar,
        muteSwitch: com.google.android.material.materialswitch.MaterialSwitch,
        isDragging: Boolean,
    ) {
        seekBar.isEnabled = ch.hasValidRange
        if (!isDragging) {
            label.text = formatMixerLabel(title, ch, ch.currentDb)
            if (ch.hasValidRange) {
                seekBar.progress = dbToProgress(ch.currentDb, ch)
            }
        }
        muteSwitch.isEnabled = ch.available && ch.muteWritable
        muteSwitch.isChecked = ch.muted
    }

    private fun dbToProgress(db: Float, ch: Uac2MixerChannelInfo): Int {
        if (!ch.hasValidRange) return 1000
        val norm = ((db - ch.minDb) / (ch.maxDb - ch.minDb)).coerceIn(0.0f, 1.0f)
        return (norm * 1000.0f).roundToInt()
    }

    private fun progressToDb(progress: Int, ch: Uac2MixerChannelInfo): Float {
        if (!ch.hasValidRange) return 0.0f
        val norm = (progress.coerceIn(0, 1000)) / 1000.0f
        val raw = ch.minDb + norm * (ch.maxDb - ch.minDb)
        return ch.clampVolumeDb(raw)
    }

    private fun formatMixerLabel(title: String, ch: Uac2MixerChannelInfo, db: Float): String {
        val tag = when {
            ch.softwareFallback -> "SW DSP"
            ch.featureUnitId > 0 -> "FU ${ch.featureUnitId}"
            else -> "FU -"
        }
        return "$title ($tag): ${fmtDb(db)} dB" + if (ch.muted) " [MUTED]" else ""
    }

    private fun fmtDb(db: Float): String = String.format(Locale.US, "%.1f", db)

    // -------------------------------------------------------------------------
    // Backing Track SAF Picker & Zero-Unplug Playback
    // -------------------------------------------------------------------------

    private fun onBackingTrackPicked(uri: Uri) {
        binding.tvBackingTrackStatus.text = "Loading selected backing track..."
        lifecycleScope.launch {
            val result = withContext(Dispatchers.IO) {
                runCatching { BackingTrackLoader.stageFromUri(this@MainActivity, uri) }
            }
            if (isDestroyed || isFinishing) return@launch
            result.onSuccess { staged ->
                stagedBackingTrack = staged
                val probeLabel = withContext(Dispatchers.IO) {
                    runCatching {
                        val rate = (client.sessionState.value as? Uac2SessionState.Streaming)?.streamInfo?.sampleRateHz ?: 44100
                        BackingTrackLoader.openSource(staged.file, rate, 2, staged.displayName).use { it.formatLabel }
                    }.getOrElse { "Audio file" }
                }
                binding.tvBackingTrackStatus.text = "Loaded: ${staged.displayName} ($probeLabel)"
                updateUiButtons()
            }.onFailure { err ->
                binding.tvBackingTrackStatus.text = "Failed to load backing track: ${err.message}"
                Toast.makeText(this@MainActivity, "Load failed: ${err.message}", Toast.LENGTH_LONG).show()
            }
        }
    }

    private fun toggleBackingTrackPlayback() {
        val pb = client.playbackStatus.value
        if (pb.active && pb.kind == TonexUac2Client.PlaybackKind.BACKING_TRACK) {
            lifecycleScope.launch { client.stopPlayback() }
            return
        }
        val staged = stagedBackingTrack ?: return
        stopSpeakerPlayback()
        lifecycleScope.launch {
            val res = client.playBackingTrack(
                file = staged.file,
                displayName = staged.displayName,
                loop = loopPlaybackEnabled,
            )
            res.onFailure { err ->
                if (!isDestroyed && !isFinishing) {
                    Toast.makeText(this@MainActivity, "Track playback failed: ${err.message}", Toast.LENGTH_LONG).show()
                }
            }
        }
    }

    private fun toggleLastWavPlayback() {
        if (isSpeakerPlaybackActive()) {
            stopSpeakerPlayback()
            updateUiButtons()
            return
        }
        val pb = client.playbackStatus.value
        if (pb.active && pb.kind == TonexUac2Client.PlaybackKind.RECORDED_WAV) {
            lifecycleScope.launch { client.stopPlayback() }
            return
        }
        val wavFile = lastWavFile?.takeIf { it.exists() && it.length() > 44L } ?: return
        val streaming = client.sessionState.value as? Uac2SessionState.Streaming
        val canUsbOut = streaming != null && streaming.streamInfo.playbackEnabled

        if (canUsbOut && !binding.swPhoneSpeaker.isChecked) {
            lifecycleScope.launch {
                val res = client.playWavToUsb(wavFile, loop = loopPlaybackEnabled)
                res.onFailure { err ->
                    if (!isDestroyed && !isFinishing) {
                        Toast.makeText(this@MainActivity, "USB WAV playback failed: ${err.message}", Toast.LENGTH_LONG).show()
                    }
                }
            }
        } else {
            startPhoneSpeakerWavPlayback(wavFile)
        }
    }

    private fun toggleTestTone() {
        val pb = client.playbackStatus.value
        if (pb.active && pb.kind == TonexUac2Client.PlaybackKind.TEST_TONE) {
            lifecycleScope.launch { client.stopPlayback() }
            return
        }
        stopSpeakerPlayback()
        lifecycleScope.launch {
            val res = client.startTestTone(frequencyHz = 440.0, amplitude = 0.25f)
            res.onFailure { err ->
                if (!isDestroyed && !isFinishing) {
                    Toast.makeText(this@MainActivity, "Tone failed: ${err.message}", Toast.LENGTH_LONG).show()
                }
            }
        }
    }

    // -------------------------------------------------------------------------
    // Phone Speaker WAV Fallback (No USB Unplugging)
    // -------------------------------------------------------------------------

    private fun isSpeakerPlaybackActive(): Boolean =
        speakerMediaPlayer != null || speakerPlaybackJob?.isActive == true

    private fun findBuiltInSpeaker(): AudioDeviceInfo? {
        val audioManager = getSystemService(AudioManager::class.java) ?: return null
        val outputs = audioManager.getDevices(AudioManager.GET_DEVICES_OUTPUTS)
        return outputs.firstOrNull { it.type == AudioDeviceInfo.TYPE_BUILTIN_SPEAKER }
            ?: outputs.firstOrNull { it.type == AudioDeviceInfo.TYPE_BUILTIN_EARPIECE }
    }

    private fun startPhoneSpeakerWavPlayback(wavFile: File) {
        stopSpeakerPlayback()
        val speaker = findBuiltInSpeaker()
        val wavBits = runCatching { WavFileReader(wavFile).use { it.bitsPerSample } }.getOrDefault(16)
        val canRouteMediaPlayer = speaker == null || Build.VERSION.SDK_INT >= Build.VERSION_CODES.P

        if (wavBits == 16 && canRouteMediaPlayer) {
            if (tryStartSpeakerMediaPlayer(wavFile, speaker)) {
                updateUiButtons()
                return
            }
        }

        binding.tvWavStatus.text = "Playing ${wavFile.name} → Phone Speaker (AudioTrack)..."
        speakerPlaybackJob = lifecycleScope.launch {
            try {
                streamWavToSpeakerTrack(wavFile, speaker)
            } catch (_: CancellationException) {
                // Normal stop
            } catch (t: Throwable) {
                if (!isDestroyed && !isFinishing) {
                    Toast.makeText(this@MainActivity, "Speaker playback failed: ${t.message}", Toast.LENGTH_LONG).show()
                }
            } finally {
                withContext(NonCancellable + Dispatchers.Main) {
                    if (!isDestroyed && !isFinishing) {
                        updateUiButtons()
                    }
                }
            }
        }
        updateUiButtons()
    }

    private fun tryStartSpeakerMediaPlayer(wavFile: File, speaker: AudioDeviceInfo?): Boolean {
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
                isLooping = binding.swLoopWav.isChecked
                if (speaker != null && Build.VERSION.SDK_INT >= Build.VERSION_CODES.P) {
                    setPreferredDevice(speaker)
                }
                setOnCompletionListener { mp ->
                    runOnUiThread {
                        if (speakerMediaPlayer === mp) {
                            stopSpeakerPlayback()
                            if (!isDestroyed && !isFinishing) {
                                binding.tvWavStatus.text = "Finished playing ${wavFile.name} → Phone Speaker."
                                updateUiButtons()
                            }
                        }
                    }
                }
                prepare()
                if (speaker != null && Build.VERSION.SDK_INT >= Build.VERSION_CODES.P) {
                    setPreferredDevice(speaker)
                }
                start()
            }
            speakerMediaPlayer = player
            binding.tvWavStatus.text = "Playing ${wavFile.name} → Phone Speaker..."
            true
        } catch (t: Throwable) {
            runCatching { player?.release() }
            false
        }
    }

    private suspend fun streamWavToSpeakerTrack(
        wavFile: File,
        speaker: AudioDeviceInfo?,
    ) = withContext(Dispatchers.IO) {
        WavFileReader(wavFile).use { reader ->
            val outChannels = if (reader.channels <= 1) 1 else 2
            val frameBytes = outChannels * 4
            val mask = if (outChannels == 1) AudioFormat.CHANNEL_OUT_MONO else AudioFormat.CHANNEL_OUT_STEREO
            val minBuf = AudioTrack.getMinBufferSize(reader.sampleRateHz, mask, AudioFormat.ENCODING_PCM_FLOAT)
                .coerceAtLeast(4096)
            val bufBytes = ((minBuf * 2 + frameBytes - 1) / frameBytes) * frameBytes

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
                        .setChannelMask(mask)
                        .setEncoding(AudioFormat.ENCODING_PCM_FLOAT)
                        .build()
                )
                .setTransferMode(AudioTrack.MODE_STREAM)
                .setBufferSizeInBytes(bufBytes)
                .build()

            try {
                if (speaker != null) track.preferredDevice = speaker
                track.play()
                val buf = FloatArray(512 * outChannels)
                while (isActive) {
                    val got = reader.readFloatInterleaved(buf, 512, outChannels)
                    if (got <= 0) {
                        if (loopPlaybackEnabled && reader.totalFrames > 0L) {
                            reader.rewind()
                            continue
                        }
                        break
                    }
                    val total = got * outChannels
                    var written = 0
                    while (written < total && isActive) {
                        val n = track.write(buf, written, total - written, AudioTrack.WRITE_BLOCKING)
                        if (n <= 0) break
                        written += n
                    }
                }
            } finally {
                runCatching { track.pause() }
                runCatching { track.flush() }
                runCatching { track.stop() }
                runCatching { track.release() }
            }
        }
    }

    private fun stopSpeakerPlayback() {
        speakerPlaybackJob?.cancel()
        speakerPlaybackJob = null
        val mp = speakerMediaPlayer
        speakerMediaPlayer = null
        if (mp != null) {
            runCatching { if (mp.isPlaying) mp.stop() }
            runCatching { mp.release() }
        }
    }

    // -------------------------------------------------------------------------
    // Meters, Telemetry, Probe & Share Helpers
    // -------------------------------------------------------------------------

    private fun updateUiButtons() {
        val state = client.sessionState.value
        val streaming = state as? Uac2SessionState.Streaming
        val busy = state is Uac2SessionState.Starting || state is Uac2SessionState.PermissionPending
        val isStreaming = streaming != null
        val hasFullDuplexOut = streaming?.streamInfo?.playbackEnabled == true
        val hasDevice = selectedDevice != null
        val pb = client.playbackStatus.value

        binding.btnProbe.isEnabled = hasDevice && !isStreaming && !busy && !probeInProgress
        binding.btnToggleCapture.isEnabled = !probeInProgress && (isStreaming || busy || hasDevice)
        binding.btnToggleCapture.text = if (isStreaming || busy) {
            getString(R.string.stop_capture)
        } else {
            getString(R.string.start_capture)
        }

        binding.btnRecordWav.isEnabled = isStreaming
        binding.swMonitorThru.isEnabled = hasFullDuplexOut
        if (!hasFullDuplexOut && binding.swMonitorThru.isChecked) {
            suppressMonitorThruCallback = true
            binding.swMonitorThru.isChecked = false
            suppressMonitorThruCallback = false
        }

        val playingBacking = pb.active && pb.kind == TonexUac2Client.PlaybackKind.BACKING_TRACK
        val playingTone = pb.active && pb.kind == TonexUac2Client.PlaybackKind.TEST_TONE
        val playingRecordedWavUsb = pb.active && pb.kind == TonexUac2Client.PlaybackKind.RECORDED_WAV

        val hasBacking = stagedBackingTrack != null
        binding.btnPlayBackingTrack.isEnabled = hasFullDuplexOut && (hasBacking || playingBacking)
        binding.btnPlayBackingTrack.text = if (playingBacking) {
            getString(R.string.stop_backing_track)
        } else {
            getString(R.string.play_backing_track)
        }

        binding.btnTestTone.isEnabled = hasFullDuplexOut || playingTone
        binding.btnTestTone.text = if (playingTone) {
            getString(R.string.stop_tone)
        } else {
            getString(R.string.start_tone)
        }

        val hasWav = lastWavFile?.exists() == true && (lastWavFile?.length() ?: 0L) > 44L
        val playingWav = isSpeakerPlaybackActive() || playingRecordedWavUsb
        binding.btnPlayWav.isEnabled = hasWav || playingWav
        binding.btnPlayWav.text = if (playingWav) {
            getString(R.string.stop_playback)
        } else {
            getString(R.string.play_last_wav)
        }
        binding.btnShareWav.isEnabled = hasWav
    }

    private fun dbToMeterProgress(db: Float): Int {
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
        info: Uac2CaptureStartResult,
        measuredFps: Double,
    ) {
        val rateStr = if (measuredFps > 0.0) String.format(Locale.US, "%,.0f", measuredFps) else "--"
        val inRingPct = if (info.ringCapacityFrames > 0) {
            (stats.ringAvailableFrames * 100) / info.ringCapacityFrames
        } else 0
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
            } else 0
            val fbStr = if (stats.feedbackRateHz > 0.0) {
                String.format(Locale.US, "%,.2f Hz", stats.feedbackRateHz)
            } else "-- Hz"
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

    private fun shareLastWav() {
        val wavFile = lastWavFile?.takeIf { it.exists() } ?: return
        runCatching {
            val uri = FileProvider.getUriForFile(this, "${packageName}.fileprovider", wavFile)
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

    private fun runProbeFlow() {
        if (probeInProgress || client.sessionState.value is Uac2SessionState.Streaming) return
        val target = selectedDevice ?: client.refreshDevices().firstOrNull() ?: return
        val allowTempDetach = binding.swTempDetachClock.isChecked
        probeInProgress = true
        updateUiButtons()
        binding.tvSummary.text = "Probing ${target.displayName} via libusb_wrap_sys_device()..."

        lifecycleScope.launch {
            val result = try {
                client.probeDevice(target, allowTempDetach)
            } finally {
                probeInProgress = false
                if (!isDestroyed && !isFinishing) updateUiButtons()
            }
            if (isDestroyed || isFinishing) return@launch

            result.onSuccess { report ->
                lastReport = report
                binding.tvSummary.text = report.toHumanReadableSummary()
                binding.tvRawJson.text = report.prettyJson
                binding.btnCopyJson.isEnabled = true
                binding.btnShareReport.isEnabled = true
            }.onFailure { err ->
                lastReport = null
                binding.tvSummary.text = "Probe failed: ${err::class.java.simpleName}: ${err.message}"
                binding.tvRawJson.text = "{}"
                binding.btnCopyJson.isEnabled = false
                binding.btnShareReport.isEnabled = false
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
                    val uri = FileProvider.getUriForFile(this@MainActivity, "${packageName}.fileprovider", outFile)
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
        existing.drop(keepCount).forEach { file ->
            runCatching { file.delete() }
        }
    }

    companion object {
        private const val TAG = "ToneXUac2Sample"
        private const val MIXER_DRAG_THROTTLE_MS = 60L
    }
}
