package com.tonex.uac2

import org.junit.Assert.assertEquals
import org.junit.Assert.assertFalse
import org.junit.Assert.assertTrue
import org.junit.Rule
import org.junit.Test
import org.junit.rules.TemporaryFolder
import java.nio.ByteBuffer
import java.nio.ByteOrder

class WavFileWriterTest {

    @get:Rule
    val tempFolder = TemporaryFolder()

    @Test
    fun buildsExact44BytePcm16HeaderFor44100Stereo() {
        val dataBytes = 44100L * 10L * 2L * 2L // 10 s stereo 16-bit
        val hdr = WavHeader.build(
            sampleRateHz = 44100,
            channels = 2,
            format = WavFormat.PCM_16,
            dataBytes = dataBytes,
        )
        assertEquals(44, hdr.size)

        val bb = ByteBuffer.wrap(hdr).order(ByteOrder.LITTLE_ENDIAN)
        assertEquals("RIFF", String(hdr, 0, 4, Charsets.US_ASCII))
        assertEquals((36L + dataBytes).toInt(), bb.getInt(4))
        assertEquals("WAVE", String(hdr, 8, 4, Charsets.US_ASCII))
        assertEquals("fmt ", String(hdr, 12, 4, Charsets.US_ASCII))
        assertEquals(16, bb.getInt(16))
        assertEquals(1, bb.getShort(20).toInt())      // PCM
        assertEquals(2, bb.getShort(22).toInt())      // stereo
        assertEquals(44100, bb.getInt(24))            // sampleRate
        assertEquals(176400, bb.getInt(28))           // byteRate
        assertEquals(4, bb.getShort(32).toInt())      // blockAlign
        assertEquals(16, bb.getShort(34).toInt())     // bitsPerSample
        assertEquals("data", String(hdr, 36, 4, Charsets.US_ASCII))
        assertEquals(dataBytes.toInt(), bb.getInt(40))
    }

    @Test
    fun writesAndPatchesPcm16WavFileCleanly() {
        val outFile = tempFolder.newFile("capture.wav")
        val frames = floatArrayOf(
            -1.0f, 1.0f,
            0.5f, -0.5f,
            0.0f, Float.NaN,
            2.0f, -2.0f,
        )

        WavFileWriter(outFile, sampleRateHz = 44100, channels = 2, format = WavFormat.PCM_16).use { w ->
            w.writeFloatInterleaved(frames, frameCount = 4)
            assertEquals(4L, w.framesWritten)
            assertEquals(16L, w.dataBytesWritten)
        }

        val bytes = outFile.readBytes()
        assertEquals(44 + 16, bytes.size)
        val bb = ByteBuffer.wrap(bytes).order(ByteOrder.LITTLE_ENDIAN)
        assertEquals("RIFF", String(bytes, 0, 4, Charsets.US_ASCII))
        assertEquals(36 + 16, bb.getInt(4))
        assertEquals(16, bb.getInt(40))

        assertEquals(-32768, bb.getShort(44).toInt())
        assertEquals(32767, bb.getShort(46).toInt())
        assertEquals(16384, bb.getShort(48).toInt())
        assertEquals(-16384, bb.getShort(50).toInt())
        assertEquals(0, bb.getShort(52).toInt())
        assertEquals(0, bb.getShort(54).toInt())
        assertEquals(32767, bb.getShort(56).toInt())
        assertEquals(-32768, bb.getShort(58).toInt())
    }

    @Test
    fun parsesCaptureStartJsonAndStatsAndComputesMeterLevels() {
        val json = """
            {
              "ok": true,
              "errorMessage": "",
              "sessionHandle": 42,
              "sampleRateHz": 44100,
              "channels": 2,
              "subslotSize": 4,
              "bitResolution": 24,
              "acInterface": 2,
              "asInInterface": 3,
              "activeAltSetting": 1,
              "endpointAddress": "0x84",
              "packetSizeBytes": 56,
              "numUrbs": 12,
              "packetsPerUrb": 32,
              "ringCapacityFrames": 16384,
              "hasClockValid": true,
              "clockValid": true,
              "pcmFormat": "S32_LE",
              "usbSpeed": "HIGH (480 Mbps)"
            }
        """.trimIndent()

        val start = Uac2CaptureStartResult.fromJson(json)
        assertTrue(start.ok)
        assertEquals(42L, start.sessionHandle)
        assertEquals(44100, start.sampleRateHz)
        assertEquals(2, start.channels)
        assertEquals("0x84", start.endpointAddress)
        assertEquals("S32_LE", start.pcmFormat)
        assertTrue(start.formatSummary().contains("44100 Hz"))
        assertTrue(start.formatSummary().contains("12×32 URBs"))

        val rawStats = longArrayOf(441000L, 80000L, 5L, 0L, 0L, 0L, 0L, 512L, 12L, 1L, 0L, 0L)
        val stats = Uac2CaptureStats.fromLongArray(rawStats)
        assertEquals(441000L, stats.totalFramesCaptured)
        assertEquals(80000L, stats.totalPacketsOk)
        assertEquals(5L, stats.totalPacketsEmpty)
        assertEquals(0L, stats.ringOverruns)
        assertEquals(512, stats.ringAvailableFrames)
        assertEquals(12, stats.inFlightUrbs)
        assertTrue(stats.running)
        assertFalse(stats.disconnected)

        // Stereo meter test: Left = constant 0.5 (-6.02 dBFS), Right = silent (-96 dBFS)
        val buf = floatArrayOf(0.5f, 0.0f, -0.5f, 0.0f, 0.5f, 0.0f, -0.5f, 0.0f)
        val levels = AudioLevelMeter.measureInterleaved(buf, frameCount = 4, channels = 2)
        assertEquals(-6.0206f, levels.leftRmsDb, 0.05f)
        assertEquals(-6.0206f, levels.leftPeakDb, 0.05f)
        assertEquals(StereoAudioLevels.MIN_DB, levels.rightRmsDb, 0.01f)
        assertEquals(StereoAudioLevels.MIN_DB, levels.rightPeakDb, 0.01f)
    }

    @Test
    fun tabS10PlusCaptureProfileAndStereoToneWavRegression() {
        // Verify default Milestone 1 capture config negotiated against TONEX Plug on
        // Samsung Galaxy Tab S10+ (MediaTek Dimensity 9300+) & S23 Ultra (Snapdragon 8 Gen 2).
        val cfg = Uac2CaptureConfig()
        assertEquals(44100, cfg.requestedSampleRateHz)
        assertEquals(12, cfg.numUrbs)
        assertEquals(0, cfg.packetsPerUrb)
        assertEquals(16384, cfg.ringCapacityFrames)

        // Simulate 100 ms (4,410 frames) of stereo capture streamed in 20 ms consumer chunks
        // (matching MainActivity's 18-20 ms polling cadence) into a 16-bit PCM WAV file.
        val sampleRate = 44100
        val channels = 2
        val totalFrames = 4410
        val chunkFrames = 882 // 20 ms @ 44.1 kHz
        val wavFile = tempFolder.newFile("tabs10plus-tonex-capture.wav")

        val chunkBuf = FloatArray(chunkFrames * channels)
        var writtenTotal = 0
        WavFileWriter(wavFile, sampleRateHz = sampleRate, channels = channels, format = WavFormat.PCM_16).use { w ->
            while (writtenTotal < totalFrames) {
                val n = minOf(chunkFrames, totalFrames - writtenTotal)
                for (f in 0 until n) {
                    val idx = writtenTotal + f
                    val phase = 2.0 * Math.PI * 1000.0 * idx.toDouble() / sampleRate.toDouble()
                    chunkBuf[f * 2] = (0.5 * kotlin.math.sin(phase)).toFloat()
                    chunkBuf[f * 2 + 1] = (0.25 * kotlin.math.cos(phase)).toFloat()
                }
                val levels = AudioLevelMeter.measureInterleaved(chunkBuf, frameCount = n, channels = channels)
                // 0.5 peak sine -> RMS ~ -9.03 dBFS, peak ~ -6.02 dBFS; 0.25 peak cosine -> ~6 dB lower
                assertEquals(-6.02f, levels.leftPeakDb, 0.2f)
                assertEquals(-12.04f, levels.rightPeakDb, 0.2f)
                w.writeFloatInterleaved(chunkBuf, frameCount = n)
                writtenTotal += n
            }
            assertEquals(totalFrames.toLong(), w.framesWritten)
        }

        val expectedBytes = 44 + totalFrames * channels * 2
        val bytes = wavFile.readBytes()
        assertEquals(expectedBytes, bytes.size)
        val bb = ByteBuffer.wrap(bytes).order(ByteOrder.LITTLE_ENDIAN)
        assertEquals("RIFF", String(bytes, 0, 4, Charsets.US_ASCII))
        assertEquals(36 + totalFrames * channels * 2, bb.getInt(4))
        assertEquals(sampleRate, bb.getInt(24))
        assertEquals(channels, bb.getShort(22).toInt())
        assertEquals(16, bb.getShort(34).toInt())
        assertEquals(totalFrames * channels * 2, bb.getInt(40))
    }

    @Test
    fun meterSanitizesNonFiniteSamplesHandlesMonoAndAccumulatesChunks() {
        // One NaN and one +Infinity must NOT poison valid 0.5 samples on L/R
        val dirtyStereo = floatArrayOf(
            0.5f, Float.NaN,
            Float.POSITIVE_INFINITY, 0.5f,
            -0.5f, Float.NEGATIVE_INFINITY,
            0.5f, -0.5f,
        )
        val levels = AudioLevelMeter.measureInterleaved(dirtyStereo, frameCount = 4, channels = 2)
        assertTrue(levels.leftRmsDb.isFinite() && levels.leftRmsDb > StereoAudioLevels.MIN_DB)
        assertTrue(levels.rightRmsDb.isFinite() && levels.rightRmsDb > StereoAudioLevels.MIN_DB)
        assertEquals(-6.02f, levels.leftPeakDb, 0.05f)
        assertEquals(-6.02f, levels.rightPeakDb, 0.05f)
        assertEquals(0.5f, levels.leftLinearPeak, 1e-6f)
        assertEquals(0.5f, levels.rightLinearPeak, 1e-6f)

        // Mono mirroring
        val mono = floatArrayOf(0.25f, -0.25f, 0.25f, -0.25f)
        val monoLevels = AudioLevelMeter.measureInterleaved(mono, frameCount = 4, channels = 1)
        assertEquals(-12.04f, monoLevels.leftRmsDb, 0.05f)
        assertEquals(monoLevels.leftRmsDb, monoLevels.rightRmsDb, 1e-6f)

        // Multi-chunk StereoAccumulator matches single-buffer measurement
        val acc = AudioLevelMeter.StereoAccumulator()
        acc.addInterleaved(dirtyStereo, frameCount = 2, channels = 2, offsetFloats = 0)
        acc.addInterleaved(dirtyStereo, frameCount = 2, channels = 2, offsetFloats = 4)
        val accLevels = acc.snapshot()
        assertEquals(levels.leftRmsDb, accLevels.leftRmsDb, 1e-5f)
        assertEquals(levels.rightRmsDb, accLevels.rightRmsDb, 1e-5f)
        assertEquals(levels.leftPeakDb, accLevels.leftPeakDb, 1e-5f)
        assertEquals(levels.rightPeakDb, accLevels.rightPeakDb, 1e-5f)

        // Integer overflow in frameCount * channels safely returns SILENT
        val overflowLevels = AudioLevelMeter.measureInterleaved(mono, frameCount = Int.MAX_VALUE, channels = 2)
        assertEquals(StereoAudioLevels.SILENT, overflowLevels)
    }

    @Test
    fun wavHeaderAndWriterRejectInvalidParamsWithoutCreatingFile() {
        // blockAlign overflow (> 65535)
        var blockAlignFailed = false
        try {
            WavHeader.build(sampleRateHz = 44100, channels = 40000, format = WavFormat.PCM_16, dataBytes = 0L)
        } catch (_: IllegalArgumentException) {
            blockAlignFailed = true
        }
        assertTrue(blockAlignFailed)

        // byteRate overflow (> 0xFFFFFFFF)
        var byteRateFailed = false
        try {
            WavHeader.build(sampleRateHz = 1_000_000_000, channels = 4, format = WavFormat.PCM_16, dataBytes = 0L)
        } catch (_: IllegalArgumentException) {
            byteRateFailed = true
        }
        assertTrue(byteRateFailed)

        // Invalid WavFileWriter constructor must NOT create or leak the file
        val badFile = tempFolder.root.resolve("should-not-exist.wav")
        var initFailed = false
        try {
            WavFileWriter(badFile, sampleRateHz = 0, channels = 2, format = WavFormat.PCM_16).close()
        } catch (_: IllegalArgumentException) {
            initFailed = true
        }
        assertTrue(initFailed)
        assertFalse(badFile.exists())

        // PCM_24 write round-trip
        val pcm24File = tempFolder.newFile("pcm24.wav")
        WavFileWriter(pcm24File, sampleRateHz = 48000, channels = 2, format = WavFormat.PCM_24).use { w ->
            w.writeFloatInterleaved(floatArrayOf(-1.0f, 1.0f, 0.0f, Float.POSITIVE_INFINITY), frameCount = 2)
            assertEquals(2L, w.framesWritten)
            assertEquals(12L, w.dataBytesWritten)
        }
        val bytes = pcm24File.readBytes()
        assertEquals(44 + 12, bytes.size)
        // -8388608 (0x800000 LE)
        assertEquals(0x00, bytes[44].toInt() and 0xFF)
        assertEquals(0x00, bytes[45].toInt() and 0xFF)
        assertEquals(0x80, bytes[46].toInt() and 0xFF)
        // +8388607 (0x7FFFFF LE)
        assertEquals(0xFF, bytes[47].toInt() and 0xFF)
        assertEquals(0xFF, bytes[48].toInt() and 0xFF)
        assertEquals(0x7F, bytes[49].toInt() and 0xFF)
        // 0.0 and +Inf sanitized to 0
        for (i in 50 until 56) {
            assertEquals(0, bytes[i].toInt() and 0xFF)
        }
    }

    @Test
    fun fullDuplexModelsAndWavFileReaderRoundTrip16And24Bit() {
        val duplexJson = """
            {
              "ok": true,
              "errorMessage": "",
              "sessionHandle": 99,
              "sampleRateHz": 44100,
              "channels": 2,
              "subslotSize": 4,
              "bitResolution": 24,
              "acInterface": 2,
              "asInInterface": 3,
              "activeAltSetting": 1,
              "endpointAddress": "0x84",
              "packetSizeBytes": 56,
              "numUrbs": 12,
              "packetsPerUrb": 32,
              "ringCapacityFrames": 16384,
              "hasClockValid": true,
              "clockValid": true,
              "pcmFormat": "S32_LE",
              "usbSpeed": "HIGH (480 Mbps)",
              "playbackEnabled": true,
              "asOutInterface": 4,
              "playbackAltSetting": 1,
              "playbackEndpointAddress": "0x03",
              "playbackPacketSizeBytes": 56,
              "playbackChannels": 2,
              "playbackSubslotSize": 4,
              "playbackBitResolution": 24,
              "playbackRingCapacityFrames": 16384,
              "playbackPcmFormat": "S32_LE",
              "hasFeedbackEndpoint": true,
              "feedbackEndpointAddress": "0x83",
              "feedbackPacketSizeBytes": 4,
              "feedbackInterval": 4
            }
        """.trimIndent()

        val start = Uac2CaptureStartResult.fromJson(duplexJson)
        assertTrue(start.ok)
        assertTrue(start.playbackEnabled)
        assertEquals(4, start.asOutInterface)
        assertEquals("0x03", start.playbackEndpointAddress)
        assertEquals(56, start.playbackPacketSizeBytes)
        assertEquals(2, start.playbackChannels)
        assertEquals(16384, start.playbackRingCapacityFrames)
        assertTrue(start.hasFeedbackEndpoint)
        assertEquals("0x83", start.feedbackEndpointAddress)
        assertTrue(start.formatSummary().contains("OUT 0x03"))
        assertTrue(start.formatSummary().contains("FB 0x83"))

        val raw20 = longArrayOf(
            441000L, 80000L, 0L, 0L, 0L, 0L, 0L, 256L, 28L, 1L, 0L, 0L,
            1L, 440990L, 0L, 4096L, 44099080L, 79998L, 0L, 10000L,
        )
        val stats = Uac2CaptureStats.fromLongArray(raw20)
        assertTrue(stats.playbackEnabled)
        assertEquals(440990L, stats.playbackFramesWritten)
        assertEquals(0L, stats.playbackUnderruns)
        assertEquals(4096, stats.playbackRingAvailable)
        assertEquals(44099.08, stats.feedbackRateHz, 0.005)
        assertEquals(79998L, stats.playbackPacketsOk)
        assertEquals(0L, stats.playbackPacketErrors)
        assertEquals(10000L, stats.feedbackPacketsOk)

        // WavFileWriter -> WavFileReader round-trip (PCM_16 & PCM_24 + rewind)
        val srcFrames = floatArrayOf(
            -1.0f, 0.5f,
            0.25f, -0.25f,
            0.0f, 0.75f,
            -0.5f, 0.125f,
        )

        for (fmt in listOf(WavFormat.PCM_16, WavFormat.PCM_24)) {
            val wavFile = tempFolder.newFile("roundtrip_${fmt.bitsPerSample}.wav")
            WavFileWriter(wavFile, sampleRateHz = 44100, channels = 2, format = fmt).use { w ->
                w.writeFloatInterleaved(srcFrames, frameCount = 4)
            }

            WavFileReader(wavFile).use { r ->
                assertEquals(44100, r.sampleRateHz)
                assertEquals(2, r.channels)
                assertEquals(fmt.bitsPerSample, r.bitsPerSample)
                assertEquals(4L, r.totalFrames)

                val out = FloatArray(8)
                assertEquals(2, r.readFloatInterleaved(out, maxFrames = 2, targetChannels = 2, offsetFloats = 0))
                assertEquals(2, r.readFloatInterleaved(out, maxFrames = 4, targetChannels = 2, offsetFloats = 4))
                assertEquals(0, r.readFloatInterleaved(out, maxFrames = 2, targetChannels = 2, offsetFloats = 0))

                val tol = if (fmt == WavFormat.PCM_24) 1e-6f else 1e-4f
                for (i in srcFrames.indices) {
                    assertEquals(srcFrames[i], out[i], tol)
                }

                // Rewind and re-read first frame cleanly
                r.rewind()
                val firstFrame = FloatArray(2)
                assertEquals(1, r.readFloatInterleaved(firstFrame, maxFrames = 1, targetChannels = 2))
                assertEquals(-1.0f, firstFrame[0], tol)
                assertEquals(0.5f, firstFrame[1], tol)
            }
        }
    }

    @Test
    fun wavFileReaderHandlesJunkChunksMonoUpmixFloat32Pcm32NegativeOffsetAndZeroFrames() {
        // 1. Build a mono 32-bit IEEE Float WAV with an odd-sized JUNK chunk (5 bytes -> padded to 6)
        //    and NaN / +Inf / out-of-range samples
        val floatWav = tempFolder.newFile("mono_float32_junk.wav")
        val floatSamples = floatArrayOf(0.5f, -1.5f, Float.NaN, Float.POSITIVE_INFINITY)
        val dataSize = floatSamples.size * 4
        val junkPayload = byteArrayOf(1, 2, 3, 4, 5) // odd length -> 1 pad byte
        val totalRiffPayload = 4 + (8 + junkPayload.size + 1) + (8 + 16) + (8 + dataSize)
        val bb = ByteBuffer.allocate(8 + totalRiffPayload).order(ByteOrder.LITTLE_ENDIAN)
        bb.put("RIFF".toByteArray(Charsets.US_ASCII))
        bb.putInt(totalRiffPayload)
        bb.put("WAVE".toByteArray(Charsets.US_ASCII))
        bb.put("JUNK".toByteArray(Charsets.US_ASCII))
        bb.putInt(junkPayload.size)
        bb.put(junkPayload)
        bb.put(0.toByte()) // RIFF word-alignment pad byte
        bb.put("fmt ".toByteArray(Charsets.US_ASCII))
        bb.putInt(16)
        bb.putShort(WavFileReader.FORMAT_IEEE_FLOAT.toShort())
        bb.putShort(1) // mono
        bb.putInt(48000)
        bb.putInt(48000 * 4)
        bb.putShort(4)
        bb.putShort(32)
        bb.put("data".toByteArray(Charsets.US_ASCII))
        bb.putInt(dataSize)
        for (s in floatSamples) {
            bb.putInt(s.toBits())
        }
        floatWav.writeBytes(bb.array())

        WavFileReader(floatWav).use { r ->
            assertEquals(48000, r.sampleRateHz)
            assertEquals(1, r.channels)
            assertEquals(32, r.bitsPerSample)
            assertEquals(4L, r.totalFrames)

            // Negative offsetFloats must safely return 0 without throwing ArrayIndexOutOfBoundsException
            val out = FloatArray(8)
            assertEquals(0, r.readFloatInterleaved(out, maxFrames = 4, targetChannels = 2, offsetFloats = -2))

            // Mono -> Stereo upmix duplicates channel 0 into both L & R
            assertEquals(4, r.readFloatInterleaved(out, maxFrames = 4, targetChannels = 2))
            assertEquals(0.5f, out[0], 1e-6f)
            assertEquals(0.5f, out[1], 1e-6f)
            assertEquals(-1.0f, out[2], 1e-6f) // -1.5 clamped
            assertEquals(-1.0f, out[3], 1e-6f)
            assertEquals(0.0f, out[4], 1e-6f)  // NaN sanitized
            assertEquals(0.0f, out[5], 1e-6f)
            assertEquals(0.0f, out[6], 1e-6f)  // +Inf sanitized
            assertEquals(0.0f, out[7], 1e-6f)
        }

        // 2. 32-bit signed integer PCM WAV + Stereo -> Mono downmix
        val pcm32Wav = tempFolder.newFile("stereo_pcm32.wav")
        val pcm32Bb = ByteBuffer.allocate(44 + 8).order(ByteOrder.LITTLE_ENDIAN)
        pcm32Bb.put("RIFF".toByteArray(Charsets.US_ASCII))
        pcm32Bb.putInt(36 + 8)
        pcm32Bb.put("WAVE".toByteArray(Charsets.US_ASCII))
        pcm32Bb.put("fmt ".toByteArray(Charsets.US_ASCII))
        pcm32Bb.putInt(16)
        pcm32Bb.putShort(WavFileReader.FORMAT_PCM.toShort())
        pcm32Bb.putShort(2) // stereo
        pcm32Bb.putInt(44100)
        pcm32Bb.putInt(44100 * 8)
        pcm32Bb.putShort(8)
        pcm32Bb.putShort(32)
        pcm32Bb.put("data".toByteArray(Charsets.US_ASCII))
        pcm32Bb.putInt(8)
        pcm32Bb.putInt(0x40000000) // L = +0.5
        pcm32Bb.putInt(Int.MIN_VALUE) // R = -1.0
        pcm32Wav.writeBytes(pcm32Bb.array())

        WavFileReader(pcm32Wav).use { r ->
            assertEquals(32, r.bitsPerSample)
            assertEquals(1L, r.totalFrames)
            val stereo = FloatArray(2)
            assertEquals(1, r.readFloatInterleaved(stereo, maxFrames = 1, targetChannels = 2))
            assertEquals(0.5f, stereo[0], 1e-6f)
            assertEquals(-1.0f, stereo[1], 1e-6f)
            r.rewind()
            val mono = FloatArray(1)
            assertEquals(1, r.readFloatInterleaved(mono, maxFrames = 1, targetChannels = 1))
            assertEquals(0.5f, mono[0], 1e-6f)
        }

        // 3. Valid 0-frame WAV (44 bytes)
        val emptyWav = tempFolder.newFile("empty.wav")
        emptyWav.writeBytes(WavHeader.build(44100, 2, WavFormat.PCM_16, dataBytes = 0L))
        WavFileReader(emptyWav).use { r ->
            assertEquals(0L, r.totalFrames)
            assertEquals(0, r.readFloatInterleaved(FloatArray(4), maxFrames = 2, targetChannels = 2))
        }
    }
}
