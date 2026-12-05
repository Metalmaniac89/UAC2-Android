package com.tonex.uac2

import android.content.Context
import android.hardware.usb.UsbDevice
import android.os.Process
import android.os.SystemClock
import android.util.Log
import kotlinx.coroutines.CancellationException
import kotlinx.coroutines.CompletableDeferred
import kotlinx.coroutines.CoroutineScope
import kotlinx.coroutines.CoroutineStart
import kotlinx.coroutines.Dispatchers
import kotlinx.coroutines.Job
import kotlinx.coroutines.NonCancellable
import kotlinx.coroutines.SupervisorJob
import kotlinx.coroutines.asCoroutineDispatcher
import kotlinx.coroutines.cancel
import kotlinx.coroutines.channels.BufferOverflow
import kotlinx.coroutines.currentCoroutineContext
import kotlinx.coroutines.delay
import kotlinx.coroutines.flow.MutableSharedFlow
import kotlinx.coroutines.flow.MutableStateFlow
import kotlinx.coroutines.flow.SharedFlow
import kotlinx.coroutines.flow.StateFlow
import kotlinx.coroutines.flow.asSharedFlow
import kotlinx.coroutines.flow.asStateFlow
import kotlinx.coroutines.isActive
import kotlinx.coroutines.launch
import kotlinx.coroutines.sync.Mutex
import kotlinx.coroutines.sync.withLock
import kotlinx.coroutines.withContext
import kotlinx.coroutines.withTimeoutOrNull
import java.io.Closeable
import java.io.File
import java.util.Locale
import java.util.concurrent.CopyOnWriteArrayList
import java.util.concurrent.Executors
import java.util.concurrent.atomic.AtomicBoolean
import java.util.concurrent.atomic.AtomicLong
import java.util.concurrent.atomic.AtomicReference
import java.util.concurrent.locks.LockSupport
import kotlin.math.PI
import kotlin.math.max
import kotlin.math.min
import kotlin.math.sin

/**
 * High-level, lifecycle-safe Kotlin Coroutines / `Flow` SDK entry point for IK Multimedia TONEX
 * Plug and generic USB Audio Class 2.0 devices on Android.
 *
 * Wraps [Uac2UsbManager], [Uac2CaptureSession], [Uac2AudioForegroundService], live ASRC + AAudio
 * monitoring, hardware Feature Unit mixer controls (`FU 2` / `FU 5`), WAV recording, and
 * zero-unplug backing-track playback while keeping the lower-level classes intact underneath.
 */
class TonexUac2Client(
    context: Context,
    externalScope: CoroutineScope? = null,
) : Closeable {

    enum class PlaybackKind {
        NONE,
        BACKING_TRACK,
        RECORDED_WAV,
        TEST_TONE,
    }

    data class RecordingStatus(
        val active: Boolean = false,
        val file: File? = null,
        val format: WavFormat = WavFormat.PCM_24,
        val elapsedSeconds: Double = 0.0,
        val maxDurationSeconds: Int? = null,
        val lastCompletedFile: File? = null,
        val lastSummary: String = "",
    )

    data class PlaybackStatus(
        val active: Boolean = false,
        val label: String = "",
        val looping: Boolean = false,
        val isTone: Boolean = false,
        val kind: PlaybackKind = PlaybackKind.NONE,
    )

    /**
     * Feeder pacing and thread-priority tuning for [playBackingTrackSource].
     *
     * File-backed backing tracks default to [FILE_DEFAULT] (4096-frame cushion, 512-frame reads,
     * 8 ms poll), while low-latency live PCM streams (metronome clicks, take review) use
     * [LIVE_STREAM] (768-frame cushion, 256-frame reads, 4 ms poll, dedicated `THREAD_PRIORITY_AUDIO`
     * feeder thread).
     */
    data class PlaybackTuning(
        val targetCushionFrames: Int = PLAYBACK_TARGET_CUSHION_FRAMES,
        val chunkFrames: Int = PLAYBACK_CHUNK_FRAMES,
        val feedPollMs: Long = PLAYBACK_FEED_POLL_MS,
        val elevateAudioThreadPriority: Boolean = false,
    ) {
        companion object {
            val FILE_DEFAULT = PlaybackTuning()

            val LIVE_STREAM = PlaybackTuning(
                targetCushionFrames = 768,
                chunkFrames = 256,
                feedPollMs = 4L,
                elevateAudioThreadPriority = true,
            )
        }
    }

    private data class PendingRecordRequest(
        val file: File,
        val format: WavFormat,
        val maxDurationSeconds: Int?,
    )

    private val appContext = context.applicationContext
    private val ownsScope = externalScope == null
    private val scope: CoroutineScope =
        externalScope ?: CoroutineScope(SupervisorJob() + Dispatchers.Default)

    val usbManager: Uac2UsbManager = Uac2UsbManager(appContext)

    private val stateMachine = Uac2SessionStateMachine()
    private val lifecycleMutex = Mutex()
    private val playbackMutex = Mutex()
    private val recordingMutex = Mutex()
    private val mixerMutex = Mutex()

    private val _attachedDevices = MutableStateFlow<List<Uac2DeviceInfo>>(emptyList())
    val attachedDevices: StateFlow<List<Uac2DeviceInfo>> = _attachedDevices.asStateFlow()

    val sessionState: StateFlow<Uac2SessionState> = stateMachine.state

    private val _telemetry = MutableStateFlow(Uac2CaptureStats.EMPTY)
    val telemetry: StateFlow<Uac2CaptureStats> = _telemetry.asStateFlow()

    private val _audioLevels = MutableStateFlow(StereoAudioLevels.SILENT)
    val audioLevels: StateFlow<StereoAudioLevels> = _audioLevels.asStateFlow()

    private val _measuredFramesPerSec = MutableStateFlow(0.0)
    val measuredFramesPerSec: StateFlow<Double> = _measuredFramesPerSec.asStateFlow()

    private val _hardwareMixer = MutableStateFlow<Uac2HardwareMixerInfo?>(null)
    val hardwareMixer: StateFlow<Uac2HardwareMixerInfo?> = _hardwareMixer.asStateFlow()

    private val _recordingStatus = MutableStateFlow(RecordingStatus())
    val recordingStatus: StateFlow<RecordingStatus> = _recordingStatus.asStateFlow()

    private val _playbackStatus = MutableStateFlow(PlaybackStatus())
    val playbackStatus: StateFlow<PlaybackStatus> = _playbackStatus.asStateFlow()

    private val _monitorThruActive = MutableStateFlow(false)
    val monitorThruActive: StateFlow<Boolean> = _monitorThruActive.asStateFlow()

    private val _capturedAudio = MutableSharedFlow<AudioChunk>(
        replay = 0,
        extraBufferCapacity = 8,
        onBufferOverflow = BufferOverflow.DROP_OLDEST,
    )
    val capturedAudio: SharedFlow<AudioChunk> = _capturedAudio.asSharedFlow()

    private val chunkListeners = CopyOnWriteArrayList<AudioChunkListener>()

    @Volatile
    var maxLivePollGapMs: Long = 0L
        private set

    @Volatile
    var livePollGapsOver20ms: Long = 0L
        private set

    @Volatile
    private var activeSession: Uac2CaptureSession? = null
    @Volatile
    private var activeDeviceId: Int = -1
    private var consumerJob: Job? = null
    private val captureThreadRef = AtomicReference<Thread?>(null)
    private val playbackJobRef = AtomicReference<Job?>(null)
    private val playbackThreadRef = AtomicReference<Thread?>(null)
    @Volatile
    private var foregroundServiceEnabled: Boolean = false
    @Volatile
    private var fgsTitle: String = ""
    @Volatile
    private var fgsBaseText: String = ""

    private val monitorThruEnabled = AtomicBoolean(false)
    private val monitorThruGen = AtomicLong(0L)
    private val recordingRequested = AtomicBoolean(false)
    private val mixBackingTrackIntoRecording = AtomicBoolean(false)
    private val backingMixRing = BackingMixRing(capacityFrames = 16384, channels = 2)
    private val pendingRecordReq = AtomicReference<PendingRecordRequest?>(null)
    private val recordFinalizedSignal = AtomicReference<CompletableDeferred<File?>?>(null)
    private val loopPlaybackFlag = AtomicBoolean(false)
    private val permissionCancelledByStop = AtomicBoolean(false)

    @Volatile
    private var pendingPermissionDeviceId: Int = -1
    @Volatile
    private var pendingPermissionDeferred: CompletableDeferred<Boolean>? = null

    private val closed = AtomicBoolean(false)

    private val fgsStopCallback: () -> Unit = {
        scope.launch {
            stop("Stopped from notification.")
        }
    }

    private val usbListener = object : Uac2UsbManager.Listener {
        override fun onDeviceAttached(device: Uac2DeviceInfo) {
            refreshDevices()
        }

        override fun onDeviceDetached(device: UsbDevice) {
            refreshDevices()
            if (pendingPermissionDeviceId == device.deviceId) {
                pendingPermissionDeferred?.complete(false)
            }
            if (activeDeviceId == device.deviceId || activeSession?.usbDevice?.deviceId == device.deviceId) {
                scope.launch {
                    stopIfDeviceActive(device.deviceId, "USB device unplugged — stopped cleanly.")
                }
            }
        }

        override fun onPermissionResult(device: Uac2DeviceInfo?, granted: Boolean) {
            refreshDevices()
            val pendingId = pendingPermissionDeviceId
            if (device == null || pendingId == -1 || device.deviceId == pendingId) {
                pendingPermissionDeferred?.complete(granted && device != null)
            }
        }
    }

    init {
        usbManager.register(usbListener)
        refreshDevices()
        Uac2AudioForegroundService.setOnStopRequestedListener(fgsStopCallback)
    }

    fun addAudioChunkListener(listener: AudioChunkListener) {
        chunkListeners.addIfAbsent(listener)
    }

    fun removeAudioChunkListener(listener: AudioChunkListener) {
        chunkListeners.remove(listener)
    }

    fun refreshDevices(includeNonAudio: Boolean = false): List<Uac2DeviceInfo> {
        val list = runCatching { usbManager.listDevices(includeNonAudio) }.getOrDefault(emptyList())
        _attachedDevices.value = list
        return list
    }

    fun currentSession(): Uac2CaptureSession? = activeSession

    suspend fun probeDevice(
        device: Uac2DeviceInfo,
        allowTemporaryDetachForClockQuery: Boolean = false,
    ): Result<Uac2ProbeReport> {
        if (!usbManager.hasPermission(device.usbDevice)) {
            val granted = awaitPermission(device)
            if (!granted) {
                return Result.failure(SecurityException("USB permission denied for ${device.displayName}"))
            }
        }
        return usbManager.probeDevice(device.usbDevice, allowTemporaryDetachForClockQuery)
    }

    /**
     * Requests Android USB permission if needed, opens a native UAC2 full-duplex session,
     * queries hardware mixer ranges (`FU 2` / `FU 5`), starts the Foreground Service when
     * [enableForegroundService] is true, and begins streaming telemetry & audio flows.
     */
    suspend fun startFullDuplex(
        device: Uac2DeviceInfo,
        config: Uac2CaptureConfig = Uac2CaptureConfig(),
        enableForegroundService: Boolean = true,
    ): Result<Uac2CaptureStartResult> = lifecycleMutex.withLock {
        if (closed.get()) {
            return@withLock Result.failure(IllegalStateException("TonexUac2Client is closed"))
        }

        // Stop any prior session cleanly first
        if (activeSession != null || consumerJob?.isActive == true) {
            stopInternalLocked()
        }

        if (!usbManager.hasPermission(device.usbDevice)) {
            permissionCancelledByStop.set(false)
            stateMachine.onRequestPermission(device.displayName, device.deviceId)
            val granted = awaitPermission(device)
            if (!granted) {
                if (permissionCancelledByStop.getAndSet(false) || closed.get()) {
                    stateMachine.onStopped()
                    return@withLock Result.failure(CancellationException("USB permission request cancelled"))
                }
                val msg = "USB permission denied for ${device.displayName}"
                stateMachine.onError(msg)
                return@withLock Result.failure(SecurityException(msg))
            }
        }

        if (closed.get()) {
            stateMachine.onStopped()
            return@withLock Result.failure(IllegalStateException("TonexUac2Client is closed"))
        }

        if (!stateMachine.onStartRequested(device.displayName, device.deviceId)) {
            stateMachine.onStopped()
            stateMachine.onStartRequested(device.displayName, device.deviceId)
        }

        val openRes = usbManager.openCaptureSession(device.usbDevice, config)
        val session = openRes.getOrElse { err ->
            val msg = err.message ?: "Failed to start UAC2 full-duplex session"
            stateMachine.onError(msg, err)
            return@withLock Result.failure(err)
        }

        // Re-check close() after openCaptureSession() (especially when using an externalScope)
        if (closed.get()) {
            withContext(NonCancellable + Dispatchers.IO) {
                session.stop()
            }
            stateMachine.onStopped()
            return@withLock Result.failure(IllegalStateException("TonexUac2Client was closed during startup"))
        }

        activeSession = session
        activeDeviceId = device.deviceId
        foregroundServiceEnabled = enableForegroundService
        stateMachine.onStreamStarted(session.streamInfo, device.displayName, device.deviceId)

        // Fetch initial hardware mixer capabilities (FU 2 & FU 5) off UI thread
        val mixer = withContext(Dispatchers.IO) { session.getHardwareMixerInfo() }
        _hardwareMixer.value = mixer

        if (enableForegroundService) {
            val rateKhz = String.format(Locale.US, "%.1f kHz", session.sampleRateHz / 1000.0)
            val modeLabel = if (session.isPlaybackEnabled) "Full-Duplex" else "Capture"
            val title = "${device.displayName} $modeLabel Active"
            val text = "$rateKhz • ${session.channels}ch ${session.streamInfo.pcmFormat}"
            fgsTitle = title
            fgsBaseText = text
            Uac2AudioForegroundService.start(
                context = appContext,
                title = title,
                text = text,
            )
        }

        val captureDispatcher = Executors.newSingleThreadExecutor { runnable ->
            Thread(
                {
                    runCatching { Process.setThreadPriority(Process.THREAD_PRIORITY_AUDIO) }
                    runnable.run()
                },
                "TonexUac2CaptureLoop",
            ).apply {
                isDaemon = true
            }
        }.asCoroutineDispatcher()

        val launchedConsumer = try {
            scope.launch(captureDispatcher, start = CoroutineStart.LAZY) {
                runConsumerLoop(session)
            }
        } catch (t: Throwable) {
            runCatching { captureDispatcher.close() }
            throw t
        }
        launchedConsumer.invokeOnCompletion {
            runCatching { captureDispatcher.close() }
        }
        consumerJob = launchedConsumer
        launchedConsumer.start()

        Result.success(session.streamInfo)
    }

    /**
     * Stops streaming, live AAudio monitoring, backing-track playback, active WAV recording,
     * and the Foreground Service cleanly. Safe to call from any thread and idempotent.
     */
    suspend fun stop(reason: String? = null) {
        // Wake any pending USB permission dialog immediately before acquiring lifecycleMutex
        permissionCancelledByStop.set(true)
        pendingPermissionDeferred?.complete(false)
        lifecycleMutex.withLock {
            stopInternalLocked()
            if (reason != null) {
                Log.i(TAG, "Session stopped: $reason")
            }
        }
    }

    private suspend fun stopIfActive(targetSession: Uac2CaptureSession, reason: String) {
        lifecycleMutex.withLock {
            if (activeSession === targetSession) {
                stopInternalLocked()
                Log.i(TAG, "Session stopped: $reason")
            }
        }
    }

    private suspend fun stopIfDeviceActive(deviceId: Int, reason: String) {
        lifecycleMutex.withLock {
            if (activeDeviceId == deviceId || activeSession?.usbDevice?.deviceId == deviceId) {
                stopInternalLocked()
                Log.i(TAG, "Session stopped: $reason")
            }
        }
    }

    private suspend fun stopInternalLocked() {
        recordingRequested.set(false)
        monitorThruGen.incrementAndGet()
        monitorThruEnabled.set(false)
        _monitorThruActive.value = false
        stopPlaybackInternal()

        val cJob = consumerJob
        consumerJob = null
        cJob?.cancel()
        LockSupport.unpark(captureThreadRef.get())
        if (cJob != null) {
            withContext(NonCancellable) {
                runCatching { cJob.join() }
            }
        }

        // Clean up any unconsumed recording request so stopRecording() waiters never hang
        pendingRecordReq.set(null)
        recordFinalizedSignal.getAndSet(null)?.complete(null)
        if (_recordingStatus.value.active) {
            _recordingStatus.value = _recordingStatus.value.copy(
                active = false,
                file = null,
                elapsedSeconds = 0.0,
            )
        }

        val session = activeSession
        activeSession = null
        activeDeviceId = -1
        if (session != null) {
            withContext(NonCancellable + Dispatchers.IO) {
                session.stop()
            }
        }

        if (foregroundServiceEnabled) {
            foregroundServiceEnabled = false
            fgsTitle = ""
            fgsBaseText = ""
            Uac2AudioForegroundService.stop(appContext)
        }

        maxLivePollGapMs = 0L
        livePollGapsOver20ms = 0L
        _hardwareMixer.value = null
        _telemetry.value = Uac2CaptureStats.EMPTY
        _audioLevels.value = StereoAudioLevels.SILENT
        _measuredFramesPerSec.value = 0.0
        stateMachine.onStopped()
    }

    /**
     * Begins recording incoming USB audio into [file] in [format] (16-bit or 24-bit PCM WAV).
     * Pass [maxDurationSeconds] = `null` for continuous manual recording, or e.g. `10` for 10s.
     */
    suspend fun startRecording(
        file: File,
        format: WavFormat = WavFormat.PCM_24,
        maxDurationSeconds: Int? = null,
    ): Result<Unit> = recordingMutex.withLock {
        val session = activeSession
        if (session == null || !session.isOpen) {
            return@withLock Result.failure(IllegalStateException("No active UAC2 session for recording"))
        }
        if (recordingRequested.get() || _recordingStatus.value.active) {
            return@withLock Result.failure(IllegalStateException("Recording is already in progress"))
        }
        file.parentFile?.mkdirs()
        recordFinalizedSignal.set(CompletableDeferred())
        pendingRecordReq.set(PendingRecordRequest(file, format, maxDurationSeconds))
        recordingRequested.set(true)
        _recordingStatus.value = _recordingStatus.value.copy(
            active = true,
            file = file,
            format = format,
            elapsedSeconds = 0.0,
            maxDurationSeconds = maxDurationSeconds,
        )
        if (foregroundServiceEnabled && fgsTitle.isNotEmpty()) {
            Uac2AudioForegroundService.updateStatus(
                context = appContext,
                title = fgsTitle,
                text = "Recording ${format.bitsPerSample}-bit WAV • $fgsBaseText",
            )
        }
        Result.success(Unit)
    }

    /**
     * Stops an active WAV recording and suspends briefly until the RIFF/WAVE header is finalized.
     */
    suspend fun stopRecording(): File? = recordingMutex.withLock {
        if (!recordingRequested.get() && !_recordingStatus.value.active) {
            return@withLock _recordingStatus.value.lastCompletedFile
        }
        recordingRequested.set(false)
        if (pendingRecordReq.getAndSet(null) != null) {
            _recordingStatus.value = _recordingStatus.value.copy(
                active = false,
                file = null,
                elapsedSeconds = 0.0,
            )
            recordFinalizedSignal.getAndSet(null)?.complete(null)
            restoreForegroundBaseStatus()
            return@withLock _recordingStatus.value.lastCompletedFile
        }
        val signal = recordFinalizedSignal.get()
        if (signal != null) {
            withTimeoutOrNull(2000L) { signal.await() } ?: _recordingStatus.value.lastCompletedFile
        } else {
            _recordingStatus.value.lastCompletedFile
        }
    }

    private fun restoreForegroundBaseStatus() {
        if (foregroundServiceEnabled && fgsTitle.isNotEmpty() && fgsBaseText.isNotEmpty()) {
            Uac2AudioForegroundService.updateStatus(
                context = appContext,
                title = fgsTitle,
                text = fgsBaseText,
            )
        }
    }

    fun setLoopPlayback(loop: Boolean) {
        loopPlaybackFlag.set(loop)
        val cur = _playbackStatus.value
        if (cur.active) {
            _playbackStatus.value = cur.copy(looping = loop)
        }
    }

    /**
     * When enabled, mixes active USB backing-track playback into recorded WAV files alongside
     * captured guitar audio (default `false` = isolated guitar track).
     */
    fun setMixBackingTrackIntoRecording(enabled: Boolean) {
        mixBackingTrackIntoRecording.set(enabled)
    }

    val isMixBackingTrackIntoRecordingEnabled: Boolean
        get() = mixBackingTrackIntoRecording.get()

    fun setMonitorThruEnabled(enabled: Boolean) {
        val gen = monitorThruGen.incrementAndGet()
        if (enabled) {
            scope.launch {
                stopPlayback()
                if (monitorThruGen.get() == gen &&
                    activeSession?.isOpen == true &&
                    activeSession?.isPlaybackEnabled == true
                ) {
                    monitorThruEnabled.set(true)
                    _monitorThruActive.value = true
                }
            }
        } else {
            monitorThruEnabled.set(false)
            _monitorThruActive.value = false
            activeSession?.finishPlayback()
        }
    }

    /**
     * Streams a recorded WAV file directly to the TONEX Plug USB ISO OUT endpoint (automatically
     * resampling when the WAV sample rate differs from the session sample rate).
     */
    suspend fun playWavToUsb(file: File, loop: Boolean = false): Result<Unit> =
        playBackingTrack(
            file = file,
            displayName = file.name,
            loop = loop,
            kind = PlaybackKind.RECORDED_WAV,
        )

    /**
     * Streams any supported backing track (`.wav`, `.mp3`, `.m4a`, `.flac`, etc.) directly to the
     * TONEX Plug USB ISO OUT endpoint with automatic sample-rate conversion to the session rate.
     */
    suspend fun playBackingTrack(
        file: File,
        displayName: String = file.name,
        loop: Boolean = false,
        kind: PlaybackKind = PlaybackKind.BACKING_TRACK,
    ): Result<Unit> {
        val session = activeSession?.takeIf { it.isOpen && it.isPlaybackEnabled }
            ?: return Result.failure(IllegalStateException("Full-duplex USB playback is not active"))

        val source = withContext(Dispatchers.IO) {
            runCatching {
                BackingTrackLoader.openSource(
                    file = file,
                    targetSampleRateHz = session.sampleRateHz,
                    targetChannels = max(1, session.playbackChannels),
                    displayName = displayName,
                )
            }
        }.getOrElse { err ->
            return Result.failure(err)
        }

        return playBackingTrackSource(source = source, loop = loop, kind = kind)
    }

    suspend fun playBackingTrackSource(
        source: BackingTrackSource,
        loop: Boolean = false,
        kind: PlaybackKind = PlaybackKind.BACKING_TRACK,
        tuning: PlaybackTuning = PlaybackTuning.FILE_DEFAULT,
    ): Result<Unit> = playbackMutex.withLock {
        val session = activeSession?.takeIf { it.isOpen && it.isPlaybackEnabled }
        if (session == null) {
            runCatching { source.close() }
            return@withLock Result.failure(IllegalStateException("Full-duplex USB playback is not active"))
        }

        monitorThruGen.incrementAndGet()
        monitorThruEnabled.set(false)
        _monitorThruActive.value = false
        stopPlaybackLocked()
        loopPlaybackFlag.set(loop)

        val label = "${source.displayName} (${source.formatLabel})"
        _playbackStatus.value = PlaybackStatus(
            active = true,
            label = label,
            looping = loop,
            isTone = false,
            kind = kind,
        )

        val dedicatedDispatcher = if (tuning.elevateAudioThreadPriority) {
            Executors.newSingleThreadExecutor { runnable ->
                Thread(
                    {
                        runCatching { Process.setThreadPriority(Process.THREAD_PRIORITY_AUDIO) }
                        runnable.run()
                    },
                    "TonexUac2PlaybackFeed",
                ).apply {
                    isDaemon = true
                }
            }.asCoroutineDispatcher()
        } else {
            null
        }
        val playbackDispatcher = dedicatedDispatcher ?: Dispatchers.IO

        val launched = try {
            scope.launch(playbackDispatcher, start = CoroutineStart.LAZY) {
                val myJob = currentCoroutineContext()[Job]
                try {
                    streamBackingSourceToUsb(session, source, tuning)
                } catch (_: CancellationException) {
                    // Normal stop
                } catch (t: Throwable) {
                    Log.e(TAG, "Backing track playback error for ${source.displayName}", t)
                } finally {
                    runCatching { source.close() }
                    session.finishPlayback()
                    if (myJob != null && playbackJobRef.compareAndSet(myJob, null)) {
                        _playbackStatus.value = PlaybackStatus()
                    }
                }
            }
        } catch (t: Throwable) {
            runCatching { dedicatedDispatcher?.close() }
            runCatching { source.close() }
            _playbackStatus.value = PlaybackStatus()
            throw t
        }
        playbackJobRef.set(launched)
        launched.invokeOnCompletion {
            runCatching { source.close() }
            if (playbackJobRef.compareAndSet(launched, null)) {
                _playbackStatus.value = PlaybackStatus()
            }
            runCatching { dedicatedDispatcher?.close() }
        }
        if (!launched.start() && launched.isCompleted) {
            return@withLock Result.failure(CancellationException("Playback scope is cancelled"))
        }
        Result.success(Unit)
    }

    suspend fun startTestTone(
        frequencyHz: Double = 440.0,
        amplitude: Float = 0.25f,
    ): Result<Unit> = playbackMutex.withLock {
        val session = activeSession?.takeIf { it.isOpen && it.isPlaybackEnabled }
            ?: return@withLock Result.failure(IllegalStateException("Full-duplex USB playback is not active"))

        monitorThruGen.incrementAndGet()
        monitorThruEnabled.set(false)
        _monitorThruActive.value = false
        stopPlaybackLocked()
        _playbackStatus.value = PlaybackStatus(
            active = true,
            label = String.format(Locale.US, "%.0f Hz Test Tone", frequencyHz),
            looping = true,
            isTone = true,
            kind = PlaybackKind.TEST_TONE,
        )

        val launched = scope.launch(Dispatchers.IO, start = CoroutineStart.LAZY) {
            val myJob = currentCoroutineContext()[Job]
            try {
                streamTestToneToUsb(session, frequencyHz, amplitude)
            } catch (_: CancellationException) {
                // Normal stop
            } finally {
                session.finishPlayback()
                if (myJob != null && playbackJobRef.compareAndSet(myJob, null)) {
                    _playbackStatus.value = PlaybackStatus()
                }
            }
        }
        playbackJobRef.set(launched)
        launched.start()
        Result.success(Unit)
    }

    suspend fun stopPlayback() {
        stopPlaybackInternal()
    }

    private suspend fun stopPlaybackInternal() = playbackMutex.withLock {
        stopPlaybackLocked()
    }

    private suspend fun stopPlaybackLocked() {
        val job = playbackJobRef.getAndSet(null)
        if (job != null) {
            job.cancel()
            LockSupport.unpark(playbackThreadRef.get())
            withContext(NonCancellable) {
                runCatching { job.join() }
            }
        }
        activeSession?.finishPlayback()
        backingMixRing.clear()
        _playbackStatus.value = PlaybackStatus()
    }

    /**
     * Enables, switches, or disables pure-NDK AAudio + ASRC live cross-clock monitoring.
     * Pass [deviceId] < 0 ([MonitorOutputDevice.OFF_DEVICE_ID]) to stop live monitoring.
     */
    suspend fun setMonitorOutput(deviceId: Int, gain: Float = 1.0f): Boolean = withContext(Dispatchers.IO) {
        val session = activeSession ?: return@withContext false
        if (deviceId < 0) {
            session.stopAudioMonitor()
            true
        } else {
            session.startAudioMonitor(deviceId, gain)
        }
    }

    fun setMonitorGain(gain: Float) {
        activeSession?.setAudioMonitorGain(gain)
    }

    suspend fun stopMonitorOutput() {
        withContext(Dispatchers.IO) {
            activeSession?.stopAudioMonitor()
        }
    }

    suspend fun refreshHardwareMixer(): Uac2HardwareMixerInfo? = mixerMutex.withLock {
        withContext(Dispatchers.IO) {
            val session = activeSession ?: return@withContext null
            val info = session.getHardwareMixerInfo()
            _hardwareMixer.value = info
            info
        }
    }

    suspend fun setCaptureMute(muted: Boolean): Boolean = mixerMutex.withLock {
        withContext(Dispatchers.IO) {
            val session = activeSession ?: return@withContext false
            val ok = session.setCaptureMute(muted)
            if (ok) _hardwareMixer.value = session.getHardwareMixerInfo()
            ok
        }
    }

    suspend fun setCaptureVolumeDb(db: Float): Boolean = mixerMutex.withLock {
        withContext(Dispatchers.IO) {
            val session = activeSession ?: return@withContext false
            val ok = session.setCaptureVolumeDb(db)
            if (ok) _hardwareMixer.value = session.getHardwareMixerInfo()
            ok
        }
    }

    suspend fun setPlaybackMute(muted: Boolean): Boolean = mixerMutex.withLock {
        withContext(Dispatchers.IO) {
            val session = activeSession ?: return@withContext false
            val ok = session.setPlaybackMute(muted)
            if (ok) _hardwareMixer.value = session.getHardwareMixerInfo()
            ok
        }
    }

    suspend fun setPlaybackVolumeDb(db: Float): Boolean = mixerMutex.withLock {
        withContext(Dispatchers.IO) {
            val session = activeSession ?: return@withContext false
            val ok = session.setPlaybackVolumeDb(db)
            if (ok) _hardwareMixer.value = session.getHardwareMixerInfo()
            ok
        }
    }

    override fun close() {
        if (!closed.compareAndSet(false, true)) return
        Uac2AudioForegroundService.clearOnStopRequestedListener(fgsStopCallback)
        permissionCancelledByStop.set(true)
        pendingPermissionDeferred?.complete(false)
        recordingRequested.set(false)
        pendingRecordReq.set(null)
        recordFinalizedSignal.getAndSet(null)?.complete(null)
        monitorThruGen.incrementAndGet()
        monitorThruEnabled.set(false)
        _monitorThruActive.value = false
        playbackJobRef.getAndSet(null)?.cancel()
        LockSupport.unpark(playbackThreadRef.get())
        consumerJob?.cancel()
        LockSupport.unpark(captureThreadRef.get())
        val session = activeSession
        activeSession = null
        activeDeviceId = -1
        if (session != null) {
            Thread({ session.stop() }, "uac2-client-close").start()
        }
        if (foregroundServiceEnabled) {
            foregroundServiceEnabled = false
            fgsTitle = ""
            fgsBaseText = ""
            Uac2AudioForegroundService.stop(appContext)
        }
        usbManager.unregister()
        if (ownsScope) {
            scope.cancel()
        }
    }

    private suspend fun awaitPermission(device: Uac2DeviceInfo): Boolean {
        val deferred = CompletableDeferred<Boolean>()
        pendingPermissionDeviceId = device.deviceId
        pendingPermissionDeferred = deferred
        usbManager.requestPermission(device.usbDevice)
        return try {
            withTimeoutOrNull(PERMISSION_TIMEOUT_MS) { deferred.await() } ?: false
        } finally {
            if (pendingPermissionDeferred === deferred) {
                pendingPermissionDeferred = null
                pendingPermissionDeviceId = -1
            }
        }
    }

    private suspend fun runConsumerLoop(session: Uac2CaptureSession) {
        val info = session.streamInfo
        val channels = max(1, info.channels)
        val pbChannels = max(1, info.playbackChannels.takeIf { it > 0 } ?: channels)
        val sampleRateHz = max(8000, info.sampleRateHz)
        val pollMaxFrames = (sampleRateHz / 25).coerceIn(1024, 4096)
        val sampleBuf = FloatArray(pollMaxFrames * channels)
        val mixRecordBuf = FloatArray(pollMaxFrames * channels)
        val monitorThruBuf = FloatArray(pollMaxFrames * pbChannels)
        val monitorPrefillSilence = FloatArray(MONITOR_THRU_PREFILL_FRAMES * pbChannels)
        val statsScratch = LongArray(Uac2CaptureStats.STATS_ARRAY_SIZE)
        val meterAcc = AudioLevelMeter.StereoAccumulator()

        var monitorThruPrimed = false
        var wasMixingBacking = false
        var wavWriter: WavFileWriter? = null
        var activeWavFormat = WavFormat.PCM_24
        var targetRecordFrames: Long? = null

        var rateWindowStartNs = SystemClock.elapsedRealtimeNanos()
        var rateWindowStartFrames = 0L
        var peakHoldL = StereoAudioLevels.MIN_DB
        var peakHoldR = StereoAudioLevels.MIN_DB
        var disconnected = false

        fun finalizeWriter(
            writer: WavFileWriter,
            format: WavFormat,
            autoCompleted: Boolean,
            writeErr: Throwable? = null,
        ) {
            val outFile = writer.file
            val frames = writer.framesWritten
            val closeErr = runCatching { writer.close() }.exceptionOrNull()
            val firstErr = writeErr ?: closeErr
            val durSec = frames.toDouble() / sampleRateHz.toDouble()
            val summary = if (firstErr != null) {
                if (frames == 0L) runCatching { outFile.delete() }
                "WAV save failed: ${firstErr.message}"
            } else {
                String.format(
                    Locale.US,
                    "Saved %s (%.2fs, %d Hz, %d-bit, %.1f KB)%s",
                    outFile.name,
                    durSec,
                    sampleRateHz,
                    format.bitsPerSample,
                    outFile.length() / 1024.0,
                    if (autoCompleted) " [complete]" else "",
                )
            }
            _recordingStatus.value = RecordingStatus(
                active = false,
                file = null,
                format = format,
                elapsedSeconds = 0.0,
                maxDurationSeconds = null,
                lastCompletedFile = if (firstErr == null) outFile else _recordingStatus.value.lastCompletedFile,
                lastSummary = summary,
            )
            recordFinalizedSignal.getAndSet(null)?.complete(if (firstErr == null) outFile else null)
            restoreForegroundBaseStatus()
        }

        val myJob = currentCoroutineContext()[Job]
        val loopThread = Thread.currentThread()
        captureThreadRef.set(loopThread)
        var lastTelemetryMeterNs = SystemClock.elapsedRealtimeNanos()
        var wasLive = false
        var lastLivePollNs = 0L
        meterAcc.reset()
        try {
            while (currentCoroutineContext().isActive && session.isOpen) {
                if (!monitorThruEnabled.get()) {
                    monitorThruPrimed = false
                }

                // Start WAV recording if requested
                if (recordingRequested.get() && wavWriter == null) {
                    val req = pendingRecordReq.getAndSet(null)
                    if (req != null) {
                        activeWavFormat = req.format
                        targetRecordFrames = req.maxDurationSeconds?.let { it.toLong() * sampleRateHz.toLong() }
                        wavWriter = runCatching {
                            WavFileWriter(req.file, sampleRateHz, channels, req.format)
                        }.onSuccess {
                            // Align backingMixRing read cursor with current USB playback ring depth so
                            // mixed backing audio aligns with what the guitarist hears in headphones.
                            val pbQueued = session.getStats(statsScratch)?.playbackRingAvailable ?: 0
                            backingMixRing.trimToTail(pbQueued)
                            wasMixingBacking = mixBackingTrackIntoRecording.get()
                        }.onFailure { err ->
                            Log.e(TAG, "Failed to open WavFileWriter", err)
                            recordingRequested.set(false)
                            _recordingStatus.value = _recordingStatus.value.copy(
                                active = false,
                                file = null,
                                lastSummary = "WAV open failed: ${err.message}",
                            )
                            recordFinalizedSignal.getAndSet(null)?.complete(null)
                            restoreForegroundBaseStatus()
                        }.getOrNull()
                    }
                }

                for (batch in 0 until 4) {
                    val got = session.readSamples(sampleBuf, pollMaxFrames)
                    if (got <= 0) break

                    meterAcc.addInterleaved(sampleBuf, got, channels)

                    // Zero-copy DSP listeners
                    for (listener in chunkListeners) {
                        runCatching { listener.onAudioChunk(sampleBuf, got, channels, sampleRateHz) }
                    }

                    // SharedFlow emission ONLY when at least one collector is subscribed (zero GC otherwise)
                    if (_capturedAudio.subscriptionCount.value > 0) {
                        val copy = sampleBuf.copyOf(got * channels)
                        _capturedAudio.tryEmit(
                            AudioChunk(
                                samples = copy,
                                frameCount = got,
                                channels = channels,
                                sampleRateHz = sampleRateHz,
                                timestampNanos = SystemClock.elapsedRealtimeNanos(),
                            )
                        )
                    }

                    // Optional Monitor Thru to TONEX Plug headphones
                    if (monitorThruEnabled.get() && session.isPlaybackEnabled) {
                        if (!monitorThruPrimed) {
                            session.writePlaybackSamples(monitorPrefillSilence, MONITOR_THRU_PREFILL_FRAMES)
                            monitorThruPrimed = true
                        }
                        if (channels == pbChannels) {
                            val count = got * channels
                            for (i in 0 until count) {
                                monitorThruBuf[i] = sampleBuf[i] * MONITOR_THRU_GAIN
                            }
                        } else {
                            for (f in 0 until got) {
                                for (c in 0 until pbChannels) {
                                    val srcCh = if (c < channels) c else (channels - 1)
                                    monitorThruBuf[f * pbChannels + c] =
                                        sampleBuf[f * channels + srcCh] * MONITOR_THRU_GAIN
                                }
                            }
                        }
                        session.writePlaybackSamples(monitorThruBuf, got)
                    }

                    // Write active WAV recording (guitar-only by default, or guitar + backing mix)
                    val writer = wavWriter
                    if (writer != null) {
                        val limit = targetRecordFrames
                        val toWrite = if (limit != null) {
                            min(got.toLong(), (limit - writer.framesWritten).coerceAtLeast(0L)).toInt()
                        } else {
                            got
                        }
                        var writeErr: Throwable? = null
                        if (toWrite > 0) {
                            val mixNow = mixBackingTrackIntoRecording.get()
                            if (mixNow && !wasMixingBacking) {
                                // Re-align cursor when toggled ON mid-recording so we never mix stale history.
                                val pbQueued = session.getStats(statsScratch)?.playbackRingAvailable ?: 0
                                backingMixRing.trimToTail(pbQueued)
                            }
                            wasMixingBacking = mixNow

                            val recordBuf = if (mixNow && backingMixRing.availableFrames() > 0) {
                                System.arraycopy(sampleBuf, 0, mixRecordBuf, 0, toWrite * channels)
                                val pbMixer = _hardwareMixer.value?.playback
                                val backingGain = if (pbMixer != null && pbMixer.available) {
                                    val effectiveDb = if (pbMixer.volumeReadable || pbMixer.softwareFallback) {
                                        pbMixer.currentDb
                                    } else {
                                        0.0f
                                    }
                                    dbToLinearGain(effectiveDb, pbMixer.muted)
                                } else {
                                    1.0f
                                }
                                backingMixRing.mixInto(mixRecordBuf, toWrite, channels, backingGain)
                                mixRecordBuf
                            } else {
                                sampleBuf
                            }
                            writeErr = runCatching {
                                writer.writeFloatInterleaved(recordBuf, toWrite)
                            }.exceptionOrNull()
                            if (writeErr != null) {
                                recordingRequested.set(false)
                            }
                        }
                        val reachedLimit = limit != null && writer.framesWritten >= limit
                        if (writeErr != null || reachedLimit || !recordingRequested.get()) {
                            recordingRequested.set(false)
                            wavWriter = null
                            wasMixingBacking = false
                            finalizeWriter(writer, activeWavFormat, autoCompleted = reachedLimit && writeErr == null, writeErr = writeErr)
                        }
                    } else {
                        wasMixingBacking = false
                    }

                    if (got < pollMaxFrames) break
                }

                // Handle manual stop during silence (checked on every poll tick for snappy stop)
                val currentWriter = wavWriter
                if (currentWriter != null && !recordingRequested.get()) {
                    wavWriter = null
                    wasMixingBacking = false
                    finalizeWriter(currentWriter, activeWavFormat, autoCompleted = false)
                }

                // Decouple telemetry, recording elapsed progress, and RMS/peak-hold metering
                // (~20 ms wall-clock cadence) from the 8 ms live-listener capture poll so bass
                // RMS windows, peak decay, and recording status updates stay consistent.
                val nowNs = SystemClock.elapsedRealtimeNanos()
                val hasLiveListeners =
                    chunkListeners.isNotEmpty() || _capturedAudio.subscriptionCount.value > 0
                if (hasLiveListeners) {
                    if (!wasLive) {
                        maxLivePollGapMs = 0L
                        livePollGapsOver20ms = 0L
                        lastLivePollNs = nowNs
                    } else if (lastLivePollNs > 0L && nowNs > lastLivePollNs) {
                        val gapMs = (nowNs - lastLivePollNs) / 1_000_000L
                        if (gapMs > maxLivePollGapMs) maxLivePollGapMs = gapMs
                        if (gapMs > 20L) livePollGapsOver20ms += 1L
                        lastLivePollNs = nowNs
                    }
                } else {
                    lastLivePollNs = 0L
                }
                wasLive = hasLiveListeners

                if (!hasLiveListeners || nowNs - lastTelemetryMeterNs >= TELEMETRY_METER_INTERVAL_NS) {
                    lastTelemetryMeterNs = nowNs
                    val activeWriter = wavWriter
                    if (activeWriter != null) {
                        val elapsed = activeWriter.framesWritten.toDouble() / sampleRateHz.toDouble()
                        _recordingStatus.value = _recordingStatus.value.copy(
                            active = true,
                            elapsedSeconds = elapsed,
                        )
                    }
                    val stats = session.getStats(statsScratch)
                    if (stats != null) {
                        _telemetry.value = stats
                        val dtNs = nowNs - rateWindowStartNs
                        if (dtNs >= 500_000_000L) {
                            val df = stats.totalFramesCaptured - rateWindowStartFrames
                            _measuredFramesPerSec.value = df.toDouble() / (dtNs.toDouble() / 1_000_000_000.0)
                            rateWindowStartNs = nowNs
                            rateWindowStartFrames = stats.totalFramesCaptured
                        }
                        if (stats.disconnected || !stats.running) {
                            disconnected = true
                            break
                        }
                    }

                    val rawLevels = meterAcc.snapshot()
                    meterAcc.reset()
                    peakHoldL = max(rawLevels.leftPeakDb, peakHoldL - PEAK_DECAY_DB_PER_TICK)
                        .coerceAtLeast(StereoAudioLevels.MIN_DB)
                    peakHoldR = max(rawLevels.rightPeakDb, peakHoldR - PEAK_DECAY_DB_PER_TICK)
                        .coerceAtLeast(StereoAudioLevels.MIN_DB)
                    _audioLevels.value = rawLevels.copy(leftPeakDb = peakHoldL, rightPeakDb = peakHoldR)
                }

                parkAudioThreadMs(
                    delayMs = if (hasLiveListeners) LIVE_LISTENER_POLL_INTERVAL_MS else POLL_INTERVAL_MS,
                    job = myJob,
                    session = session,
                )
            }
        } finally {
            captureThreadRef.compareAndSet(loopThread, null)
            val dangling = wavWriter
            wavWriter = null
            if (dangling != null) {
                finalizeWriter(dangling, activeWavFormat, autoCompleted = false)
            }
            if (disconnected && !closed.get()) {
                scope.launch {
                    stopIfActive(session, "USB device disconnected — session stopped cleanly.")
                }
            }
        }
    }

    private suspend fun streamBackingSourceToUsb(
        session: Uac2CaptureSession,
        source: BackingTrackSource,
        tuning: PlaybackTuning = PlaybackTuning.FILE_DEFAULT,
    ) {
        val channels = max(1, session.playbackChannels)
        val chunkFrames = tuning.chunkFrames.coerceIn(64, 4096)
        val targetCushion = tuning.targetCushionFrames.coerceIn(chunkFrames, 16384)
        val feedPollMs = tuning.feedPollMs.coerceIn(1L, 50L)
        val useDirectPark = tuning.elevateAudioThreadPriority
        val myJob = currentCoroutineContext()[Job]
        val loopThread = Thread.currentThread()
        if (useDirectPark) {
            playbackThreadRef.set(loopThread)
        }
        val buf = FloatArray(chunkFrames * channels)
        val statsScratch = LongArray(Uac2CaptureStats.STATS_ARRAY_SIZE)
        var finishedCleanly = false

        try {
            while (currentCoroutineContext().isActive && session.isOpen) {
                val stats = session.getStats(statsScratch)
                if (stats != null && (stats.disconnected || !stats.running)) break

                val queued = stats?.playbackRingAvailable ?: 0
                if (queued >= targetCushion) {
                    if (useDirectPark) {
                        parkAudioThreadMs(feedPollMs, myJob, session)
                    } else {
                        delay(feedPollMs)
                    }
                    continue
                }

                val got = source.readFrames(buf, chunkFrames)
                if (got <= 0) {
                    if (loopPlaybackFlag.get()) {
                        source.rewind()
                        continue
                    }
                    finishedCleanly = true
                    break
                }

                if (!pushAllFrames(session, buf, got, useDirectPark = useDirectPark, job = myJob)) break
                backingMixRing.write(buf, got, channels)
            }

            if (finishedCleanly) {
                session.finishPlayback()
                while (currentCoroutineContext().isActive && session.isOpen) {
                    val stats = session.getStats(statsScratch) ?: break
                    if (stats.disconnected || !stats.running || stats.playbackRingAvailable <= 0) break
                    if (useDirectPark) {
                        parkAudioThreadMs(feedPollMs, myJob, session)
                    } else {
                        delay(feedPollMs)
                    }
                }
            }
        } finally {
            if (useDirectPark) {
                playbackThreadRef.compareAndSet(loopThread, null)
            }
            backingMixRing.clear()
        }
    }

    private suspend fun streamTestToneToUsb(
        session: Uac2CaptureSession,
        frequencyHz: Double,
        amplitude: Float,
    ) {
        val sampleRate = max(8000, session.sampleRateHz)
        val channels = max(1, session.playbackChannels)
        val buf = FloatArray(PLAYBACK_CHUNK_FRAMES * channels)
        val statsScratch = LongArray(Uac2CaptureStats.STATS_ARRAY_SIZE)
        val phaseStep = 2.0 * PI * frequencyHz / sampleRate.toDouble()
        val fadeInFrames = max(1, sampleRate / 100)
        var phase = 0.0
        var totalGenerated = 0L

        while (currentCoroutineContext().isActive && session.isOpen) {
            val stats = session.getStats(statsScratch)
            if (stats != null && (stats.disconnected || !stats.running)) break

            val queued = stats?.playbackRingAvailable ?: 0
            if (queued >= PLAYBACK_TARGET_CUSHION_FRAMES) {
                delay(PLAYBACK_FEED_POLL_MS)
                continue
            }

            for (f in 0 until PLAYBACK_CHUNK_FRAMES) {
                val env = if (totalGenerated < fadeInFrames) {
                    totalGenerated.toFloat() / fadeInFrames.toFloat()
                } else {
                    1.0f
                }
                val s = (sin(phase) * amplitude.toDouble()).toFloat() * env
                phase += phaseStep
                if (phase >= 2.0 * PI) phase -= 2.0 * PI
                val base = f * channels
                for (c in 0 until channels) {
                    buf[base + c] = s
                }
                totalGenerated++
            }
            if (!pushAllFrames(session, buf, PLAYBACK_CHUNK_FRAMES)) break
        }
    }

    private suspend fun pushAllFrames(
        session: Uac2CaptureSession,
        buffer: FloatArray,
        frameCount: Int,
        useDirectPark: Boolean = false,
        job: Job? = null,
    ): Boolean {
        val channels = session.playbackChannels
        if (!session.isPlaybackEnabled || channels <= 0) return false
        var sent = 0
        while (sent < frameCount && session.isOpen && currentCoroutineContext().isActive) {
            val wrote = session.writePlaybackSamples(
                inInterleaved = buffer,
                numFrames = frameCount - sent,
                offsetFloats = sent * channels,
            )
            if (wrote < 0) return false
            if (wrote == 0) {
                if (useDirectPark) {
                    parkAudioThreadMs(4L, job, session)
                } else {
                    delay(4L)
                }
                continue
            }
            sent += wrote
        }
        return sent == frameCount
    }

    private fun parkAudioThreadMs(
        delayMs: Long,
        job: Job?,
        session: Uac2CaptureSession,
    ) {
        if (delayMs <= 0L) return
        val deadlineNs = System.nanoTime() + delayMs * 1_000_000L
        while (job?.isActive != false && session.isOpen) {
            if (Thread.interrupted()) break
            val remNs = deadlineNs - System.nanoTime()
            if (remNs <= 0L) break
            LockSupport.parkNanos(remNs)
        }
    }

    companion object {
        private const val TAG = "TonexUac2Client"
        private const val POLL_INTERVAL_MS = 18L
        private const val LIVE_LISTENER_POLL_INTERVAL_MS = 8L
        private const val TELEMETRY_METER_INTERVAL_NS = 20_000_000L
        private const val PEAK_DECAY_DB_PER_TICK = 0.8f
        private const val MONITOR_THRU_GAIN = 0.5f
        private const val MONITOR_THRU_PREFILL_FRAMES = 1536
        private const val PLAYBACK_CHUNK_FRAMES = 512
        private const val PLAYBACK_TARGET_CUSHION_FRAMES = 4096
        private const val PLAYBACK_FEED_POLL_MS = 8L
        private const val PERMISSION_TIMEOUT_MS = 30_000L

        internal fun dbToLinearGain(db: Float, muted: Boolean): Float {
            if (muted || !db.isFinite() || db <= -96.0f) return 0.0f
            val clamped = db.coerceIn(-96.0f, 12.0f)
            return Math.pow(10.0, clamped / 20.0).toFloat().coerceIn(0.0f, 4.0f)
        }
    }
}

/**
 * Thread-safe bounded ring buffer holding recent backing-track frames so optional
 * guitar + backing-track WAV recording mixes time-aligned audio without allocations.
 */
internal class BackingMixRing(
    private val capacityFrames: Int = 16384,
    private val channels: Int = 2,
) {
    init {
        require(capacityFrames > 0) { "capacityFrames must be positive" }
        require(channels > 0) { "channels must be positive" }
    }

    private val buf = FloatArray(capacityFrames * channels)
    private var readIdx = 0L
    private var writeIdx = 0L

    @Synchronized
    fun clear() {
        readIdx = 0L
        writeIdx = 0L
    }

    @Synchronized
    fun availableFrames(): Int = (writeIdx - readIdx).toInt().coerceIn(0, capacityFrames)

    @Synchronized
    fun write(src: FloatArray, frameCount: Int, srcChannels: Int) {
        if (frameCount <= 0 || srcChannels <= 0) return
        val maxFit = min(frameCount, src.size / srcChannels)
        for (f in 0 until maxFit) {
            val slot = (writeIdx % capacityFrames).toInt()
            val dstBase = slot * channels
            val srcBase = f * srcChannels
            for (c in 0 until channels) {
                val srcCh = if (c < srcChannels) c else (srcChannels - 1)
                buf[dstBase + c] = src[srcBase + srcCh]
            }
            writeIdx++
            if (writeIdx - readIdx > capacityFrames.toLong()) {
                readIdx = writeIdx - capacityFrames.toLong()
            }
        }
    }

    @Synchronized
    fun trimToTail(keepFrames: Int) {
        val clamped = keepFrames.coerceIn(0, capacityFrames).toLong()
        val avail = writeIdx - readIdx
        if (avail > clamped) {
            readIdx = writeIdx - clamped
        }
    }

    @Synchronized
    fun mixInto(dst: FloatArray, frameCount: Int, dstChannels: Int, backingGain: Float = 1.0f): Int {
        if (frameCount <= 0 || dstChannels <= 0) return 0
        val safeGain = if (backingGain.isFinite()) backingGain else 0.0f
        val avail = (writeIdx - readIdx).toInt().coerceAtLeast(0)
        val toMix = min(min(frameCount, avail), dst.size / dstChannels)
        for (f in 0 until toMix) {
            val slot = (readIdx % capacityFrames).toInt()
            val srcBase = slot * channels
            val dstBase = f * dstChannels
            for (c in 0 until dstChannels) {
                val srcCh = if (c < channels) c else (channels - 1)
                val mixed = dst[dstBase + c] + buf[srcBase + srcCh] * safeGain
                dst[dstBase + c] = if (mixed.isFinite()) mixed.coerceIn(-1.0f, 1.0f) else dst[dstBase + c]
            }
            readIdx++
        }
        return toMix
    }
}
