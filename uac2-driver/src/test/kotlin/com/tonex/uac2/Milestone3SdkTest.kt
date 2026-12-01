package com.tonex.uac2

import org.junit.Assert.assertEquals
import org.junit.Assert.assertFalse
import org.junit.Assert.assertTrue
import org.junit.Rule
import org.junit.Test
import org.junit.rules.TemporaryFolder
import java.io.File
import kotlin.math.PI
import kotlin.math.abs
import kotlin.math.sin

class Milestone3SdkTest {

    @get:Rule
    val tempFolder = TemporaryFolder()

    @Test
    fun stateMachineTransitionsCleanly() {
        val sm = Uac2SessionStateMachine()
        assertEquals(Uac2SessionState.Idle, sm.current)
        assertFalse(sm.isActiveOrBusy)

        assertTrue(sm.onRequestPermission("TONEX Plug", 42))
        assertTrue(sm.current is Uac2SessionState.PermissionPending)
        assertTrue(sm.isActiveOrBusy)

        // Reject starting a different device while permission is pending
        assertFalse(sm.onStartRequested("Other Device", 99))
        assertTrue(sm.onStartRequested("TONEX Plug", 42))
        assertTrue(sm.current is Uac2SessionState.Starting)

        val streamInfo = Uac2CaptureStartResult(
            ok = true,
            errorMessage = "",
            sessionHandle = 1L,
            sampleRateHz = 44100,
            channels = 2,
            subslotSize = 4,
            bitResolution = 24,
            acInterface = 2,
            asInInterface = 3,
            activeAltSetting = 1,
            endpointAddress = "0x84",
            packetSizeBytes = 56,
            numUrbs = 12,
            packetsPerUrb = 32,
            ringCapacityFrames = 16384,
            hasClockValid = true,
            clockValid = true,
            pcmFormat = "S32_LE",
            usbSpeed = "HIGH (480 Mbps)",
            playbackEnabled = true,
        )
        assertTrue(sm.onStreamStarted(streamInfo, "TONEX Plug", 42))
        val streaming = sm.current as Uac2SessionState.Streaming
        assertEquals(44100, streaming.streamInfo.sampleRateHz)
        assertTrue(sm.isActiveOrBusy)

        // Cannot double-start while streaming
        assertFalse(sm.onStartRequested("TONEX Plug", 42))

        sm.onError("USB disconnected")
        assertTrue(sm.current is Uac2SessionState.Error)
        assertFalse(sm.isActiveOrBusy)

        // Recovery from Error -> Starting is allowed
        assertTrue(sm.onStartRequested("TONEX Plug", 42))
        sm.onStopped()
        assertEquals(Uac2SessionState.Idle, sm.current)
    }

    @Test
    fun hardwareMixerParsingAndClamping() {
        val json = """
            {
              "capture": {
                "available": true,
                "featureUnitId": 2,
                "channels": 2,
                "muteReadable": true,
                "muteWritable": true,
                "muted": false,
                "volumeReadable": true,
                "volumeWritable": true,
                "minDb": -64.0,
                "maxDb": 0.0,
                "resDb": 0.5,
                "currentDb": -6.0
              },
              "playback": {
                "available": true,
                "featureUnitId": 5,
                "channels": 2,
                "muteReadable": true,
                "muteWritable": true,
                "muted": true,
                "volumeReadable": true,
                "volumeWritable": true,
                "minDb": -48.0,
                "maxDb": 6.0,
                "resDb": 1.0,
                "currentDb": -12.0
              }
            }
        """.trimIndent()

        val mixer = Uac2HardwareMixerInfo.fromJson(json)
        assertTrue(mixer.capture.hasValidRange)
        assertEquals(2, mixer.capture.featureUnitId)
        assertEquals(-6.0f, mixer.capture.currentDb, 1e-4f)
        assertFalse(mixer.capture.muted)

        assertEquals(-64.0f, mixer.capture.clampVolumeDb(-100.0f), 1e-4f)
        assertEquals(0.0f, mixer.capture.clampVolumeDb(+12.0f), 1e-4f)
        assertEquals(-10.0f, mixer.capture.clampVolumeDb(-10.2f), 1e-4f)
        assertEquals(-10.5f, mixer.capture.clampVolumeDb(-10.3f), 1e-4f)
        assertEquals(0.0f, mixer.capture.clampVolumeDb(Float.NaN), 1e-4f)
        assertEquals(-64.0f, mixer.capture.clampVolumeDb(Float.NEGATIVE_INFINITY), 1e-4f)
        assertEquals(0.0f, mixer.capture.clampVolumeDb(Float.POSITIVE_INFINITY), 1e-4f)

        assertTrue(mixer.playback.hasValidRange)
        assertEquals(5, mixer.playback.featureUnitId)
        assertTrue(mixer.playback.muted)
        assertEquals(-11.0f, mixer.playback.clampVolumeDb(-11.4f), 1e-4f)
        assertEquals(-12.0f, mixer.playback.clampVolumeDb(-11.6f), 1e-4f)
    }

    @Test
    fun captureStatsBackwardsCompatibleAcross12_20_24Elements() {
        val raw12 = LongArray(12).apply {
            this[0] = 44100L
            this[9] = 1L
        }
        val s12 = Uac2CaptureStats.fromLongArray(raw12)
        assertEquals(44100L, s12.totalFramesCaptured)
        assertTrue(s12.running)
        assertFalse(s12.playbackEnabled)
        assertFalse(s12.monitorActive)

        val raw20 = LongArray(20).apply {
            this[0] = 88200L
            this[12] = 1L
            this[16] = 44099080L
        }
        val s20 = Uac2CaptureStats.fromLongArray(raw20)
        assertTrue(s20.playbackEnabled)
        assertEquals(44099.08, s20.feedbackRateHz, 1e-3)
        assertFalse(s20.monitorActive)

        val raw24 = LongArray(24).apply {
            this[0] = 132300L
            this[12] = 1L
            this[20] = 1L
            this[21] = 48000L
            this[22] = 2L
            this[23] = 27450L
        }
        val s24 = Uac2CaptureStats.fromLongArray(raw24)
        assertTrue(s24.monitorActive)
        assertEquals(48000, s24.monitorSampleRateHz)
        assertEquals(2L, s24.monitorUnderruns)
        assertEquals(27.45, s24.monitorLatencyMs, 1e-3)
    }

    @Test
    fun streamingResamplerPassthroughAnd48kTo44100Conversion() {
        // 1. Exact passthrough
        val pass = PcmStreamingResampler(44100, 44100, 2)
        assertTrue(pass.isPassthrough)
        val inPass = FloatArray(128 * 2) { it * 0.001f }
        val outPass = FloatArray(128 * 2)
        val resPass = pass.processBlock(inPass, 128, outPass, 128)
        assertEquals(128, resPass.consumedInFrames)
        assertEquals(128, resPass.producedOutFrames)
        for (i in inPass.indices) {
            assertEquals(inPass[i], outPass[i], 0.0f)
        }

        // 2. 48 kHz -> 44.1 kHz downsampling over 0.5 seconds of 440 Hz stereo sine
        val resampler = PcmStreamingResampler(48000, 44100, 2)
        assertFalse(resampler.isPassthrough)
        val totalInFrames = 24000
        val input = FloatArray(totalInFrames * 2)
        for (f in 0 until totalInFrames) {
            val s = (0.7 * sin(2.0 * PI * 440.0 * f.toDouble() / 48000.0)).toFloat()
            input[f * 2] = s
            input[f * 2 + 1] = -s
        }

        val outAll = ArrayList<Float>(22500 * 2)
        val chunkOut = FloatArray(512 * 2)
        var offset = 0
        var guard = 0
        while (offset < totalInFrames && guard++ < 500) {
            val chunkIn = minOf(256, totalInFrames - offset)
            val r = resampler.processBlock(
                inInterleaved = input,
                inFrames = chunkIn,
                outInterleaved = chunkOut,
                maxOutFrames = 512,
                inOffsetFloats = offset * 2,
            )
            offset += r.consumedInFrames
            for (i in 0 until r.producedOutFrames * 2) {
                outAll.add(chunkOut[i])
            }
            if (r.consumedInFrames == 0 && r.producedOutFrames == 0) break
        }
        val flushed = resampler.flush(chunkOut, 512)
        for (i in 0 until flushed * 2) {
            outAll.add(chunkOut[i])
        }

        val outFrames = outAll.size / 2
        assertTrue("Expected ~22050 frames, got $outFrames", outFrames in 22030..22070)

        // Verify stereo anti-phase preservation and finite bounds
        var maxPeak = 0.0f
        for (f in 200 until outFrames - 200) {
            val l = outAll[f * 2]
            val r = outAll[f * 2 + 1]
            assertTrue(l.isFinite() && r.isFinite())
            assertEquals("L/R anti-phase preserved", l, -r, 1e-4f)
            if (abs(l) > maxPeak) maxPeak = abs(l)
        }
        assertEquals("Passband amplitude preserved at 440 Hz", 0.7f, maxPeak, 0.02f)
    }

    @Test
    fun wavBackingTrackSourceResamples48kWavTo44100AndRewinds() {
        val wavFile = File(tempFolder.root, "backing_48k.wav")
        val srcFrames = 4800 // 100 ms @ 48 kHz
        val srcBuf = FloatArray(srcFrames * 2)
        for (f in 0 until srcFrames) {
            val v = (0.5 * sin(2.0 * PI * 440.0 * f.toDouble() / 48000.0)).toFloat()
            srcBuf[f * 2] = v
            srcBuf[f * 2 + 1] = v
        }
        WavFileWriter(wavFile, sampleRateHz = 48000, channels = 2, format = WavFormat.PCM_24).use { w ->
            w.writeFloatInterleaved(srcBuf, srcFrames)
        }

        WavBackingTrackSource(wavFile, targetSampleRateHz = 44100, targetChannels = 2).use { src ->
            assertEquals(48000, src.sourceSampleRateHz)
            assertEquals(44100, src.targetSampleRateHz)
            assertTrue(src.formatLabel.contains("48000Hz"))
            assertTrue(src.formatLabel.contains("44100Hz"))

            val readBuf = FloatArray(512 * 2)
            var pass1Frames = 0
            while (true) {
                val n = src.readFrames(readBuf, 512)
                if (n <= 0) break
                pass1Frames += n
            }
            assertTrue("Expected ~4410 frames @ 44.1 kHz, got $pass1Frames", pass1Frames in 4390..4430)

            // Rewind and read again cleanly for looping
            src.rewind()
            var pass2Frames = 0
            while (true) {
                val n = src.readFrames(readBuf, 512)
                if (n <= 0) break
                pass2Frames += n
            }
            assertEquals(pass1Frames, pass2Frames)

            // Small-chunk read must preserve tail flush frames (within +/-1 frame FP boundary)
            src.rewind()
            val tinyBuf = FloatArray(17 * 2)
            var tinyFrames = 0
            while (true) {
                val n = src.readFrames(tinyBuf, 17)
                if (n <= 0) break
                tinyFrames += n
            }
            assertTrue(
                "Expected tiny-chunk read ($tinyFrames) to match pass1 ($pass1Frames) within +/-1 frame",
                abs(pass1Frames - tinyFrames) <= 1,
            )
        }
    }

    @Test
    fun hardwareMixerClampHandlesInvertedAndNonFiniteBoundsAndResamplerGuardsBadOffsets() {
        // Inverted range + NaN must not throw IllegalArgumentException
        assertEquals(0.0f, Uac2MixerChannelInfo.clampAndQuantizeDb(Float.NaN, 0.0f, -12.0f, 0.5f), 1e-6f)
        assertEquals(0.0f, Uac2MixerChannelInfo.clampAndQuantizeDb(-6.0f, Float.NaN, 0.0f, 0.5f), 1e-6f)

        // Resampler guards negative and out-of-bounds offsets cleanly
        val resampler = PcmStreamingResampler(48000, 44100, 2)
        val input = FloatArray(64)
        val output = FloatArray(64)
        val badNeg = resampler.processBlock(input, 16, output, 16, inOffsetFloats = -2, outOffsetFloats = 0)
        assertEquals(0, badNeg.consumedInFrames)
        assertEquals(0, badNeg.producedOutFrames)
        val badOob = resampler.processBlock(input, 16, output, 16, inOffsetFloats = 0, outOffsetFloats = 100)
        assertEquals(0, badOob.consumedInFrames)
        assertEquals(0, badOob.producedOutFrames)
    }

    @Test
    fun backingMixRingTrimsToTailAndMixesWithGainAndClamp() {
        val ring = BackingMixRing(capacityFrames = 64, channels = 2)
        val backing = FloatArray(20 * 2) { idx -> ((idx / 2) + 1) * 0.05f }
        ring.write(backing, 20, 2)
        assertEquals(20, ring.availableFrames())

        // Keep only the last 4 frames (frames 16..19 -> values 0.85, 0.90, 0.95, 1.00)
        ring.trimToTail(4)
        assertEquals(4, ring.availableFrames())

        val guitar = FloatArray(4 * 2) { 0.30f }
        val mixed = ring.mixInto(guitar, 4, 2, backingGain = 0.5f)
        assertEquals(4, mixed)
        assertEquals(0, ring.availableFrames())

        // Frame 0: 0.30 + 0.85 * 0.5 = 0.725
        assertEquals(0.725f, guitar[0], 1e-4f)
        // Frame 3: 0.30 + 1.00 * 0.5 = 0.800
        assertEquals(0.800f, guitar[6], 1e-4f)

        // Verify clipping protection at +/-1.0
        ring.write(floatArrayOf(0.9f, -0.9f), 1, 2)
        val loud = floatArrayOf(0.8f, -0.8f)
        ring.mixInto(loud, 1, 2, backingGain = 1.0f)
        assertEquals(1.0f, loud[0], 1e-6f)
        assertEquals(-1.0f, loud[1], 1e-6f)

        // Verify softwareFallback JSON flag parsing
        val swJson = """{"capture":{"available":true,"featureUnitId":2,"softwareFallback":true,"volumeWritable":true,"minDb":-60.0,"maxDb":6.0,"resDb":0.5}}"""
        val parsed = Uac2HardwareMixerInfo.fromJson(swJson)
        assertTrue(parsed.capture.softwareFallback)
        assertEquals(6.0f, parsed.capture.maxDb, 1e-4f)
    }

    @Test
    fun backingMixRingWrapAroundNonFiniteGainAndDbConversion() {
        val ring = BackingMixRing(capacityFrames = 8, channels = 2)
        // Write 12 frames into capacity-8 ring -> oldest 4 overwritten, keeping frames 4..11
        val src = FloatArray(12 * 2) { idx -> ((idx / 2) + 1) * 0.05f }
        ring.write(src, 12, 2)
        assertEquals(8, ring.availableFrames())

        // Trim tail across wrap boundary to last 3 frames (frames 9, 10, 11 -> 0.50, 0.55, 0.60)
        ring.trimToTail(3)
        assertEquals(3, ring.availableFrames())

        val dst = FloatArray(3 * 2) { 0.10f }
        val mixed = ring.mixInto(dst, 3, 2, backingGain = 1.0f)
        assertEquals(3, mixed)
        assertEquals(0.60f, dst[0], 1e-4f)
        assertEquals(0.65f, dst[2], 1e-4f)
        assertEquals(0.70f, dst[4], 1e-4f)

        // Non-finite backingGain must be sanitized to 0.0 (leaves guitar audio untouched)
        ring.write(floatArrayOf(0.5f, -0.5f), 1, 2)
        val guitarOnly = floatArrayOf(0.25f, -0.25f)
        ring.mixInto(guitarOnly, 1, 2, backingGain = Float.NaN)
        assertEquals(0.25f, guitarOnly[0], 1e-6f)
        assertEquals(-0.25f, guitarOnly[1], 1e-6f)

        // dbToLinearGain edge cases
        assertEquals(1.0f, TonexUac2Client.dbToLinearGain(0.0f, false), 1e-5f)
        assertEquals(0.0f, TonexUac2Client.dbToLinearGain(0.0f, true), 1e-6f)
        assertEquals(0.0f, TonexUac2Client.dbToLinearGain(Float.NaN, false), 1e-6f)
        assertEquals(0.0f, TonexUac2Client.dbToLinearGain(-96.0f, false), 1e-6f)
        assertEquals(0.501187f, TonexUac2Client.dbToLinearGain(-6.0f, false), 1e-3f)
        assertEquals(1.995262f, TonexUac2Client.dbToLinearGain(6.0f, false), 1e-3f)
    }
}
