package com.tonex.uac2

import android.content.Context
import android.media.AudioFormat
import android.media.MediaCodec
import android.media.MediaExtractor
import android.media.MediaFormat
import android.net.Uri
import android.os.Build
import android.provider.OpenableColumns
import android.util.Log
import java.io.Closeable
import java.io.File
import java.io.IOException
import java.nio.ByteOrder
import kotlin.math.min

/**
 * Streaming backing-track audio source outputting interleaved float32 frames at [targetSampleRateHz]
 * and [targetChannels] (typically 44,100 Hz stereo for TONEX Plug ISO OUT playback).
 */
interface BackingTrackSource : Closeable {
    val displayName: String
    val sourceSampleRateHz: Int
    val targetSampleRateHz: Int
    val sourceChannels: Int
    val targetChannels: Int
    val formatLabel: String

    /**
     * Reads up to [maxFrames] interleaved float32 frames at [targetSampleRateHz] into [outInterleaved].
     * Returns number of frames read (`0` at EOF).
     */
    @Throws(IOException::class)
    fun readFrames(outInterleaved: FloatArray, maxFrames: Int): Int

    /** Seeks back to the beginning for seamless loop playback. */
    @Throws(IOException::class)
    fun rewind()
}

/**
 * Backing-track source backed by [WavFileReader] (16/24/32-bit PCM & 32-bit IEEE Float WAV)
 * with automatic high-quality resampling via [PcmStreamingResampler] when the WAV sample rate
 * differs from [targetSampleRateHz] (e.g., 48 kHz -> 44.1 kHz).
 */
class WavBackingTrackSource(
    file: File,
    override val targetSampleRateHz: Int,
    override val targetChannels: Int = 2,
    override val displayName: String = file.name,
) : BackingTrackSource {

    private val reader = WavFileReader(file)
    override val sourceSampleRateHz: Int = reader.sampleRateHz
    override val sourceChannels: Int = reader.channels
    override val formatLabel: String = buildString {
        append(if (reader.formatTag == WavFileReader.FORMAT_IEEE_FLOAT) "WAV Float32" else "WAV PCM${reader.bitsPerSample}")
        append(" ${sourceSampleRateHz}Hz ${sourceChannels}ch")
        if (sourceSampleRateHz != targetSampleRateHz) {
            append(" → ${targetSampleRateHz}Hz")
        }
    }

    private val resampler = PcmStreamingResampler(
        srcSampleRateHz = sourceSampleRateHz,
        dstSampleRateHz = targetSampleRateHz,
        channels = targetChannels,
    )
    private val rawChunkBuf = FloatArray(RAW_CHUNK_FRAMES * targetChannels)
    private var rawAvailableFrames = 0
    private var rawOffsetFrames = 0
    private var eofReached = false
    private var flushZerosRemaining = PcmStreamingResampler.LOOKAHEAD_FRAMES
    private val flushZeros = FloatArray(PcmStreamingResampler.LOOKAHEAD_FRAMES * targetChannels)

    override fun readFrames(outInterleaved: FloatArray, maxFrames: Int): Int {
        if (maxFrames <= 0) return 0
        if (resampler.isPassthrough) {
            return reader.readFloatInterleaved(
                outInterleaved = outInterleaved,
                maxFrames = maxFrames,
                targetChannels = targetChannels,
            )
        }

        var producedTotal = 0
        var guard = 0
        while (producedTotal < maxFrames && guard++ < 64) {
            if (rawOffsetFrames >= rawAvailableFrames && !eofReached) {
                val read = reader.readFloatInterleaved(
                    outInterleaved = rawChunkBuf,
                    maxFrames = RAW_CHUNK_FRAMES,
                    targetChannels = targetChannels,
                )
                if (read <= 0) {
                    eofReached = true
                    rawAvailableFrames = 0
                    rawOffsetFrames = 0
                } else {
                    rawAvailableFrames = read
                    rawOffsetFrames = 0
                }
            }

            if (rawOffsetFrames < rawAvailableFrames) {
                val res = resampler.processBlock(
                    inInterleaved = rawChunkBuf,
                    inFrames = rawAvailableFrames - rawOffsetFrames,
                    outInterleaved = outInterleaved,
                    maxOutFrames = maxFrames - producedTotal,
                    inOffsetFloats = rawOffsetFrames * targetChannels,
                    outOffsetFloats = producedTotal * targetChannels,
                )
                rawOffsetFrames += res.consumedInFrames
                producedTotal += res.producedOutFrames
                if (res.consumedInFrames == 0 && res.producedOutFrames == 0) break
            } else if (eofReached) {
                // Drain any frames still queued in resampler staging, then feed trailing lookahead zeros.
                val res = resampler.processBlock(
                    inInterleaved = flushZeros,
                    inFrames = flushZerosRemaining,
                    outInterleaved = outInterleaved,
                    maxOutFrames = maxFrames - producedTotal,
                    inOffsetFloats = 0,
                    outOffsetFloats = producedTotal * targetChannels,
                )
                flushZerosRemaining -= res.consumedInFrames
                producedTotal += res.producedOutFrames
                if (res.consumedInFrames == 0 && res.producedOutFrames == 0) break
            } else {
                break
            }
        }
        return producedTotal
    }

    override fun rewind() {
        reader.rewind()
        resampler.reset()
        rawAvailableFrames = 0
        rawOffsetFrames = 0
        eofReached = false
        flushZerosRemaining = PcmStreamingResampler.LOOKAHEAD_FRAMES
    }

    override fun close() {
        reader.close()
    }

    companion object {
        private const val RAW_CHUNK_FRAMES = 1024
    }
}

/**
 * Backing-track source using Android [MediaExtractor] + [MediaCodec] to decode compressed audio
 * (`.mp3`, `.m4a`, `.aac`, `.flac`, `.ogg`, etc.) directly to interleaved float32 PCM and
 * automatically resample to [targetSampleRateHz] via [PcmStreamingResampler].
 */
class MediaCodecBackingTrackSource(
    private val file: File,
    override val targetSampleRateHz: Int,
    override val targetChannels: Int = 2,
    override val displayName: String = file.name,
) : BackingTrackSource {

    private var extractor: MediaExtractor? = null
    private var codec: MediaCodec? = null
    private var codecStarted = false
    private var trackIndex = -1
    private var mimeShort: String = "AUDIO"
    private var pcmEncoding = AudioFormat.ENCODING_PCM_16BIT
    private var resampler: PcmStreamingResampler

    override var sourceSampleRateHz: Int = 44100
        private set
    override var sourceChannels: Int = 2
        private set
    override var formatLabel: String = ""
        private set

    private val bufferInfo = MediaCodec.BufferInfo()
    private var inputEos = false
    private var outputEos = false
    private var flushZerosRemaining = PcmStreamingResampler.LOOKAHEAD_FRAMES
    private val flushZeros = FloatArray(PcmStreamingResampler.LOOKAHEAD_FRAMES * targetChannels)
    private var eosTryAgainCount = 0
    private var decodedBuf = FloatArray(4096 * targetChannels)
    private var decodedFrames = 0
    private var decodedOffset = 0
    private var closed = false

    init {
        val ext = MediaExtractor()
        extractor = ext
        var openedOk = false
        try {
            ext.setDataSource(file.absolutePath)
            var foundIdx = -1
            var foundFormat: MediaFormat? = null
            for (i in 0 until ext.trackCount) {
                val fmt = ext.getTrackFormat(i)
                val mime = fmt.getString(MediaFormat.KEY_MIME).orEmpty()
                if (mime.startsWith("audio/")) {
                    foundIdx = i
                    foundFormat = fmt
                    break
                }
            }
            if (foundIdx < 0 || foundFormat == null) {
                throw IOException("No audio track found in $displayName")
            }

            trackIndex = foundIdx
            ext.selectTrack(trackIndex)
            val mime = foundFormat.getString(MediaFormat.KEY_MIME)
                ?: throw IOException("Audio track missing MIME type")
            mimeShort = mime.removePrefix("audio/").uppercase()
            sourceSampleRateHz = foundFormat.getInteger(MediaFormat.KEY_SAMPLE_RATE)
            sourceChannels = foundFormat.getInteger(MediaFormat.KEY_CHANNEL_COUNT)
            if (Build.VERSION.SDK_INT >= Build.VERSION_CODES.N &&
                foundFormat.containsKey(MediaFormat.KEY_PCM_ENCODING)
            ) {
                pcmEncoding = foundFormat.getInteger(MediaFormat.KEY_PCM_ENCODING)
            }

            val dec = MediaCodec.createDecoderByType(mime)
            codec = dec
            dec.configure(foundFormat, null, null, 0)
            dec.start()
            codecStarted = true

            resampler = PcmStreamingResampler(
                srcSampleRateHz = sourceSampleRateHz,
                dstSampleRateHz = targetSampleRateHz,
                channels = targetChannels,
            )
            formatLabel = buildFormatLabel()
            openedOk = true
        } finally {
            if (!openedOk) {
                if (codecStarted) {
                    runCatching { codec?.stop() }
                }
                runCatching { codec?.release() }
                runCatching { extractor?.release() }
                codec = null
                extractor = null
                codecStarted = false
            }
        }
    }

    private fun buildFormatLabel(): String = buildString {
        append("$mimeShort ${sourceSampleRateHz}Hz ${sourceChannels}ch")
        if (sourceSampleRateHz != targetSampleRateHz) {
            append(" → ${targetSampleRateHz}Hz")
        }
    }

    override fun readFrames(outInterleaved: FloatArray, maxFrames: Int): Int {
        if (closed || maxFrames <= 0) return 0
        var producedTotal = 0
        var guard = 0

        while (producedTotal < maxFrames && guard++ < 128) {
            if (decodedOffset >= decodedFrames && !outputEos) {
                decodeNextPacket()
            }

            if (decodedOffset < decodedFrames) {
                val res = resampler.processBlock(
                    inInterleaved = decodedBuf,
                    inFrames = decodedFrames - decodedOffset,
                    outInterleaved = outInterleaved,
                    maxOutFrames = maxFrames - producedTotal,
                    inOffsetFloats = decodedOffset * targetChannels,
                    outOffsetFloats = producedTotal * targetChannels,
                )
                decodedOffset += res.consumedInFrames
                producedTotal += res.producedOutFrames
                if (res.consumedInFrames == 0 && res.producedOutFrames == 0) break
            } else if (outputEos) {
                if (resampler.isPassthrough) {
                    break
                }
                val res = resampler.processBlock(
                    inInterleaved = flushZeros,
                    inFrames = flushZerosRemaining,
                    outInterleaved = outInterleaved,
                    maxOutFrames = maxFrames - producedTotal,
                    inOffsetFloats = 0,
                    outOffsetFloats = producedTotal * targetChannels,
                )
                flushZerosRemaining -= res.consumedInFrames
                producedTotal += res.producedOutFrames
                if (res.consumedInFrames == 0 && res.producedOutFrames == 0) break
            }
        }
        return producedTotal
    }

    private fun decodeNextPacket() {
        val ext = extractor ?: return
        val dec = codec ?: return
        decodedFrames = 0
        decodedOffset = 0

        for (step in 0 until 24) {
            if (!inputEos) {
                val inIdx = dec.dequeueInputBuffer(CODEC_TIMEOUT_US)
                if (inIdx >= 0) {
                    val inBuf = dec.getInputBuffer(inIdx)
                    if (inBuf != null) {
                        val sampleSize = ext.readSampleData(inBuf, 0)
                        if (sampleSize < 0) {
                            dec.queueInputBuffer(inIdx, 0, 0, 0L, MediaCodec.BUFFER_FLAG_END_OF_STREAM)
                            inputEos = true
                        } else {
                            dec.queueInputBuffer(inIdx, 0, sampleSize, ext.sampleTime, 0)
                            ext.advance()
                        }
                    }
                }
            }

            val outIdx = dec.dequeueOutputBuffer(bufferInfo, CODEC_TIMEOUT_US)
            when {
                outIdx >= 0 -> {
                    eosTryAgainCount = 0
                    val isEos = (bufferInfo.flags and MediaCodec.BUFFER_FLAG_END_OF_STREAM) != 0
                    try {
                        val outBuf = dec.getOutputBuffer(outIdx)
                        if (outBuf != null && bufferInfo.size > 0) {
                            outBuf.position(bufferInfo.offset)
                            outBuf.limit(bufferInfo.offset + bufferInfo.size)
                            outBuf.order(ByteOrder.LITTLE_ENDIAN)
                            extractPcmToDecodedBuf(outBuf, bufferInfo.size)
                        }
                    } finally {
                        dec.releaseOutputBuffer(outIdx, false)
                    }
                    if (isEos) {
                        outputEos = true
                    }
                    if (decodedFrames > 0 || outputEos) {
                        return
                    }
                }
                outIdx == MediaCodec.INFO_OUTPUT_FORMAT_CHANGED -> {
                    val newFmt = dec.outputFormat
                    if (Build.VERSION.SDK_INT >= Build.VERSION_CODES.N &&
                        newFmt.containsKey(MediaFormat.KEY_PCM_ENCODING)
                    ) {
                        pcmEncoding = newFmt.getInteger(MediaFormat.KEY_PCM_ENCODING)
                    }
                    if (newFmt.containsKey(MediaFormat.KEY_CHANNEL_COUNT)) {
                        val newCh = newFmt.getInteger(MediaFormat.KEY_CHANNEL_COUNT)
                        if (newCh > 0) {
                            sourceChannels = newCh
                        }
                    }
                    if (newFmt.containsKey(MediaFormat.KEY_SAMPLE_RATE)) {
                        val newRate = newFmt.getInteger(MediaFormat.KEY_SAMPLE_RATE)
                        if (newRate > 0 && newRate != sourceSampleRateHz) {
                            sourceSampleRateHz = newRate
                            resampler = PcmStreamingResampler(
                                srcSampleRateHz = sourceSampleRateHz,
                                dstSampleRateHz = targetSampleRateHz,
                                channels = targetChannels,
                            )
                        }
                    }
                    formatLabel = buildFormatLabel()
                }
                outIdx == MediaCodec.INFO_TRY_AGAIN_LATER -> {
                    if (inputEos) {
                        if (++eosTryAgainCount >= MAX_EOS_TRY_AGAIN) {
                            outputEos = true
                            return
                        }
                        continue
                    }
                }
            }
        }
    }

    private fun extractPcmToDecodedBuf(buf: java.nio.ByteBuffer, sizeBytes: Int) {
        if (sizeBytes <= 0) return
        val srcCh = sourceChannels.coerceAtLeast(1)
        val bytesPerSample = when (pcmEncoding) {
            AudioFormat.ENCODING_PCM_FLOAT -> 4
            ENCODING_PCM_32BIT_COMPAT -> 4
            ENCODING_PCM_24BIT_PACKED_COMPAT -> 3
            AudioFormat.ENCODING_PCM_8BIT -> 1
            else -> 2
        }
        val frameBytes = srcCh * bytesPerSample
        if (frameBytes <= 0) return
        val frameCount = sizeBytes / frameBytes
        if (frameCount <= 0) return

        val neededFloats = frameCount * targetChannels
        if (decodedBuf.size < neededFloats) {
            decodedBuf = FloatArray(neededFloats)
        }

        val frameSamples = FloatArray(srcCh)
        var dstIdx = 0
        for (f in 0 until frameCount) {
            for (c in 0 until srcCh) {
                frameSamples[c] = when (pcmEncoding) {
                    AudioFormat.ENCODING_PCM_FLOAT -> {
                        val v = buf.float
                        if (v.isFinite()) v.coerceIn(-1.0f, 1.0f) else 0.0f
                    }
                    ENCODING_PCM_32BIT_COMPAT -> {
                        buf.int.toFloat() * SCALE_INT32
                    }
                    ENCODING_PCM_24BIT_PACKED_COMPAT -> {
                        val b0 = buf.get().toInt() and 0xFF
                        val b1 = buf.get().toInt() and 0xFF
                        val b2 = buf.get().toInt() // signed MSB
                        val s24 = (b2 shl 16) or (b1 shl 8) or b0
                        s24.toFloat() * SCALE_INT24
                    }
                    AudioFormat.ENCODING_PCM_8BIT -> {
                        (((buf.get().toInt() and 0xFF) - 128).toFloat() / 128.0f)
                    }
                    else -> {
                        buf.short.toFloat() * SCALE_INT16
                    }
                }
            }
            for (outCh in 0 until targetChannels) {
                val srcIdx = if (outCh < srcCh) outCh else (srcCh - 1)
                decodedBuf[dstIdx++] = frameSamples[srcIdx]
            }
        }
        decodedFrames = frameCount
        decodedOffset = 0
    }

    override fun rewind() {
        if (closed) throw IOException("MediaCodecBackingTrackSource is closed")
        extractor?.seekTo(0L, MediaExtractor.SEEK_TO_CLOSEST_SYNC)
        codec?.flush()
        resampler.reset()
        inputEos = false
        outputEos = false
        flushZerosRemaining = PcmStreamingResampler.LOOKAHEAD_FRAMES
        eosTryAgainCount = 0
        decodedFrames = 0
        decodedOffset = 0
    }

    override fun close() {
        if (closed) return
        closed = true
        if (codecStarted) {
            runCatching { codec?.stop() }
            codecStarted = false
        }
        runCatching { codec?.release() }
        runCatching { extractor?.release() }
        codec = null
        extractor = null
    }

    companion object {
        private const val CODEC_TIMEOUT_US = 10_000L
        private const val MAX_EOS_TRY_AGAIN = 50
        private const val SCALE_INT16 = 1.0f / 32768.0f
        private const val SCALE_INT24 = 1.0f / 8388608.0f
        private const val SCALE_INT32 = 1.0f / 2147483648.0f
        // AudioFormat.ENCODING_PCM_24BIT_PACKED (API 31+) & ENCODING_PCM_32BIT (API 31+)
        private const val ENCODING_PCM_24BIT_PACKED_COMPAT = 21
        private const val ENCODING_PCM_32BIT_COMPAT = 22
    }
}

/**
 * Helper to stage a user-picked SAF document [Uri] (`.wav`, `.mp3`, `.m4a`, `.flac`, etc.) into
 * app cache and open the appropriate [BackingTrackSource] targeting [targetSampleRateHz].
 */
object BackingTrackLoader {
    private const val TAG = "BackingTrackLoader"

    data class StagedTrack(
        val file: File,
        val displayName: String,
    )

    @Throws(IOException::class)
    fun stageFromUri(context: Context, uri: Uri): StagedTrack {
        val resolver = context.contentResolver
        val displayName = resolveDisplayName(context, uri) ?: "backing-track"
        val ext = displayName.substringAfterLast('.', "").lowercase()
            .takeIf { it.length in 1..6 && it.all(Char::isLetterOrDigit) }
            ?: "audio"

        val cacheDir = File(context.cacheDir, "backing_tracks").apply { mkdirs() }
        // Keep only the most recent 3 staged tracks to avoid unbounded cache growth
        cacheDir.listFiles()?.sortedByDescending { it.lastModified() }?.drop(2)?.forEach {
            runCatching { it.delete() }
        }
        val outFile = File(cacheDir, "track-${System.currentTimeMillis()}.$ext")

        resolver.openInputStream(uri)?.use { input ->
            outFile.outputStream().use { output ->
                input.copyTo(output, bufferSize = 32 * 1024)
            }
        } ?: throw IOException("Unable to open selected audio URI: $uri")

        if (outFile.length() <= 0L) {
            runCatching { outFile.delete() }
            throw IOException("Selected audio file is empty")
        }
        return StagedTrack(file = outFile, displayName = displayName)
    }

    @Throws(IOException::class)
    fun openSource(
        file: File,
        targetSampleRateHz: Int,
        targetChannels: Int = 2,
        displayName: String = file.name,
    ): BackingTrackSource {
        // Try RIFF/WAVE reader first (handles 16/24/32-bit PCM & 32-bit float WAVs natively)
        if (isRiffWaveFile(file)) {
            return WavBackingTrackSource(
                file = file,
                targetSampleRateHz = targetSampleRateHz,
                targetChannels = targetChannels,
                displayName = displayName,
            )
        }
        // Fallback to Android MediaExtractor + MediaCodec for MP3 / M4A / AAC / FLAC / OGG
        Log.i(TAG, "Opening compressed backing track via MediaCodec: $displayName")
        return MediaCodecBackingTrackSource(
            file = file,
            targetSampleRateHz = targetSampleRateHz,
            targetChannels = targetChannels,
            displayName = displayName,
        )
    }

    private fun isRiffWaveFile(file: File): Boolean {
        if (!file.exists() || file.length() < 12L) return false
        return runCatching {
            val hdr = ByteArray(12)
            file.inputStream().use { it.read(hdr) == 12 } &&
                String(hdr, 0, 4, Charsets.US_ASCII) == "RIFF" &&
                String(hdr, 8, 4, Charsets.US_ASCII) == "WAVE"
        }.getOrDefault(false)
    }

    private fun resolveDisplayName(context: Context, uri: Uri): String? {
        return runCatching {
            context.contentResolver.query(
                uri,
                arrayOf(OpenableColumns.DISPLAY_NAME),
                null,
                null,
                null,
            )?.use { cursor ->
                if (cursor.moveToFirst()) cursor.getString(0) else null
            }
        }.getOrNull()?.takeIf { it.isNotBlank() } ?: uri.lastPathSegment
    }
}
