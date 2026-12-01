package com.tonex.uac2

import java.io.Closeable
import java.io.File
import java.io.IOException
import java.io.RandomAccessFile
import kotlin.math.min

/**
 * Streaming RIFF/WAVE reader supporting 16-bit PCM, 24-bit packed PCM, and 32-bit IEEE Float WAVs.
 *
 * Designed for zero-unplug playback into [Uac2CaptureSession.writePlaybackSamples]:
 * - Skips non-audio RIFF chunks (`LIST`, `JUNK`, `fact`, `bext`, etc.) cleanly.
 * - Supports seeking back to start ([rewind]) for continuous full-duplex soak loops.
 * - Reuses an internal byte scratch buffer so streaming reads allocate zero per-chunk garbage.
 */
class WavFileReader(val file: File) : Closeable {

    val formatTag: Int
    val channels: Int
    val sampleRateHz: Int
    val bitsPerSample: Int
    val blockAlign: Int
    val dataOffsetBytes: Long
    val dataSizeBytes: Long
    val totalFrames: Long

    private val raf: RandomAccessFile
    private var framesRead: Long = 0L
    private var byteScratch = ByteArray(0)
    private var closed = false

    val currentFrame: Long
        get() = framesRead

    val durationSeconds: Double
        get() = if (sampleRateHz > 0) totalFrames.toDouble() / sampleRateHz.toDouble() else 0.0

    init {
        val handle = RandomAccessFile(file, "r")
        var openedOk = false
        try {
            val fileLen = handle.length()
            if (fileLen < 44L) {
                throw IOException("File too short to be a valid WAV (${fileLen} bytes)")
            }

            val riffHeader = ByteArray(12)
            handle.readFully(riffHeader)
            if (String(riffHeader, 0, 4, Charsets.US_ASCII) != "RIFF" ||
                String(riffHeader, 8, 4, Charsets.US_ASCII) != "WAVE"
            ) {
                throw IOException("Not a RIFF/WAVE file")
            }

            var foundFmt = false
            var foundData = false
            var parsedTag = 0
            var parsedChannels = 0
            var parsedRateLong = 0L
            var parsedBits = 0
            var parsedAlign = 0
            var parsedDataOffset = 0L
            var parsedDataSize = 0L

            val chunkHdr = ByteArray(8)
            var pos = 12L
            while (pos + 8L <= fileLen) {
                handle.seek(pos)
                handle.readFully(chunkHdr)
                val id = String(chunkHdr, 0, 4, Charsets.US_ASCII)
                val size = readU32Le(chunkHdr, 4)
                val payloadPos = pos + 8L
                if (payloadPos > fileLen) break
                val clampedSize = min(size, fileLen - payloadPos)

                when (id) {
                    "fmt " -> {
                        if (clampedSize < 16L) {
                            throw IOException("Truncated WAV fmt chunk ($clampedSize bytes)")
                        }
                        val fmtBuf = ByteArray(16)
                        handle.readFully(fmtBuf)
                        parsedTag = readU16Le(fmtBuf, 0)
                        parsedChannels = readU16Le(fmtBuf, 2)
                        parsedRateLong = readU32Le(fmtBuf, 4)
                        parsedAlign = readU16Le(fmtBuf, 12)
                        parsedBits = readU16Le(fmtBuf, 14)
                        foundFmt = true
                        if (foundData) break
                    }
                    "data" -> {
                        parsedDataOffset = payloadPos
                        parsedDataSize = clampedSize
                        foundData = true
                        if (foundFmt) break
                    }
                }

                // RIFF chunks are word-aligned (padded by 1 byte if chunk size is odd)
                val paddedSize = if ((size and 1L) != 0L) size + 1L else size
                val nextPos = payloadPos + paddedSize
                if (nextPos <= pos) break
                pos = nextPos
            }

            if (!foundFmt || !foundData) {
                throw IOException("WAV missing required fmt or data chunk")
            }
            if (parsedChannels <= 0 || parsedChannels > 8 ||
                parsedRateLong <= 0L || parsedRateLong > Int.MAX_VALUE.toLong()
            ) {
                throw IOException("Unsupported WAV geometry: ${parsedRateLong}Hz ${parsedChannels}ch")
            }

            val supported = (parsedTag == FORMAT_PCM && (parsedBits == 16 || parsedBits == 24 || parsedBits == 32)) ||
                (parsedTag == FORMAT_IEEE_FLOAT && parsedBits == 32)
            if (!supported) {
                throw IOException("Unsupported WAV format tag=$parsedTag bits=$parsedBits")
            }

            val expectedAlign = parsedChannels * (parsedBits / 8)
            val resolvedAlign = if (parsedAlign >= expectedAlign) parsedAlign else expectedAlign

            formatTag = parsedTag
            channels = parsedChannels
            sampleRateHz = parsedRateLong.toInt()
            bitsPerSample = parsedBits
            blockAlign = resolvedAlign
            dataOffsetBytes = parsedDataOffset
            dataSizeBytes = parsedDataSize
            totalFrames = parsedDataSize / resolvedAlign.toLong()

            handle.seek(dataOffsetBytes)
            raf = handle
            openedOk = true
        } finally {
            if (!openedOk) {
                runCatching { handle.close() }
            }
        }
    }

    /**
     * Seeks back to the beginning of the `data` chunk.
     */
    @Throws(IOException::class)
    fun rewind() {
        if (closed) throw IOException("WavFileReader is closed")
        raf.seek(dataOffsetBytes)
        framesRead = 0L
    }

    /**
     * Reads up to [maxFrames] interleaved normalized `[-1.0, +1.0]` float32 frames into [outInterleaved],
     * converting mono WAVs to stereo (or preserving channel count) according to [targetChannels].
     *
     * Returns the number of frames read (`0` at EOF).
     */
    @Throws(IOException::class)
    fun readFloatInterleaved(
        outInterleaved: FloatArray,
        maxFrames: Int,
        targetChannels: Int = channels,
        offsetFloats: Int = 0,
    ): Int {
        if (closed) throw IOException("WavFileReader is closed")
        if (maxFrames <= 0 || targetChannels <= 0 || offsetFloats < 0 || offsetFloats >= outInterleaved.size) {
            return 0
        }

        val remainingFrames = (totalFrames - framesRead).coerceAtLeast(0L)
        if (remainingFrames == 0L) return 0

        val maxFitFrames = (outInterleaved.size - offsetFloats) / targetChannels
        val maxSafeScratchFrames = (Int.MAX_VALUE / blockAlign).toLong()
        val framesToRead = min(
            min(maxFrames.toLong(), remainingFrames),
            min(maxFitFrames.toLong(), maxSafeScratchFrames),
        ).toInt()
        if (framesToRead <= 0) return 0

        val bytesToRead = framesToRead * blockAlign
        if (byteScratch.size < bytesToRead) {
            byteScratch = ByteArray(bytesToRead)
        }

        var totalBytesGot = 0
        while (totalBytesGot < bytesToRead) {
            val n = raf.read(byteScratch, totalBytesGot, bytesToRead - totalBytesGot)
            if (n <= 0) break
            totalBytesGot += n
        }

        val actualFrames = totalBytesGot / blockAlign
        if (actualFrames <= 0) return 0

        val bytesPerSrcSample = bitsPerSample / 8
        var dstIdx = offsetFloats

        for (frame in 0 until actualFrames) {
            val frameBase = frame * blockAlign
            for (outCh in 0 until targetChannels) {
                val srcCh = if (outCh < channels) outCh else (channels - 1)
                val sampleOff = frameBase + srcCh * bytesPerSrcSample
                outInterleaved[dstIdx++] = decodeSample(byteScratch, sampleOff)
            }
        }

        framesRead += actualFrames.toLong()
        return actualFrames
    }

    private fun decodeSample(buf: ByteArray, offset: Int): Float = when {
        formatTag == FORMAT_PCM && bitsPerSample == 16 -> {
            val lo = buf[offset].toInt() and 0xFF
            val hi = buf[offset + 1].toInt()
            val s16 = (hi shl 8) or lo
            s16.toFloat() * SCALE_INT16
        }
        formatTag == FORMAT_PCM && bitsPerSample == 24 -> {
            val b0 = buf[offset].toInt() and 0xFF
            val b1 = buf[offset + 1].toInt() and 0xFF
            val b2 = buf[offset + 2].toInt() // sign-extended
            val s24 = (b2 shl 16) or (b1 shl 8) or b0
            s24.toFloat() * SCALE_INT24
        }
        formatTag == FORMAT_PCM && bitsPerSample == 32 -> {
            val s32 = (buf[offset].toInt() and 0xFF) or
                ((buf[offset + 1].toInt() and 0xFF) shl 8) or
                ((buf[offset + 2].toInt() and 0xFF) shl 16) or
                ((buf[offset + 3].toInt() and 0xFF) shl 24)
            s32.toFloat() * SCALE_INT32
        }
        formatTag == FORMAT_IEEE_FLOAT && bitsPerSample == 32 -> {
            val bits = (buf[offset].toInt() and 0xFF) or
                ((buf[offset + 1].toInt() and 0xFF) shl 8) or
                ((buf[offset + 2].toInt() and 0xFF) shl 16) or
                ((buf[offset + 3].toInt() and 0xFF) shl 24)
            val v = Float.fromBits(bits)
            if (v.isFinite()) v.coerceIn(-1.0f, 1.0f) else 0.0f
        }
        else -> 0.0f
    }

    override fun close() {
        if (closed) return
        closed = true
        runCatching { raf.close() }
    }

    companion object {
        const val FORMAT_PCM = 1
        const val FORMAT_IEEE_FLOAT = 3

        private const val SCALE_INT16 = 1.0f / 32768.0f
        private const val SCALE_INT24 = 1.0f / 8388608.0f
        private const val SCALE_INT32 = 1.0f / 2147483648.0f

        private fun readU16Le(buf: ByteArray, offset: Int): Int =
            (buf[offset].toInt() and 0xFF) or ((buf[offset + 1].toInt() and 0xFF) shl 8)

        private fun readU32Le(buf: ByteArray, offset: Int): Long =
            (buf[offset].toLong() and 0xFFL) or
                ((buf[offset + 1].toLong() and 0xFFL) shl 8) or
                ((buf[offset + 2].toLong() and 0xFFL) shl 16) or
                ((buf[offset + 3].toLong() and 0xFFL) shl 24)
    }
}
