package com.tonex.uac2

import java.io.BufferedOutputStream
import java.io.Closeable
import java.io.File
import java.io.FileOutputStream
import java.io.IOException
import java.io.RandomAccessFile
import kotlin.math.roundToInt

enum class WavFormat(val bitsPerSample: Int, val formatTag: Int) {
    /** 16-bit signed PCM — universally supported by Android MediaPlayer, AudioTrack, and desktop DAWs. */
    PCM_16(bitsPerSample = 16, formatTag = 1),

    /** 24-bit signed packed PCM. */
    PCM_24(bitsPerSample = 24, formatTag = 1),
}

object WavHeader {
    const val HEADER_SIZE_BYTES = 44
    const val MAX_WAV_DATA_BYTES = 0xFFFFFFFFL - 36L

    /**
     * Builds an exact 44-byte RIFF/WAVE header (RIFF + fmt  + data chunks).
     */
    fun build(
        sampleRateHz: Int,
        channels: Int,
        format: WavFormat,
        dataBytes: Long,
    ): ByteArray {
        require(sampleRateHz > 0) { "sampleRateHz must be > 0" }
        require(channels > 0) { "channels must be > 0" }
        require(dataBytes in 0L..MAX_WAV_DATA_BYTES) { "dataBytes out of 32-bit RIFF range: $dataBytes" }

        val bytesPerSample = format.bitsPerSample / 8
        val blockAlignLong = channels.toLong() * bytesPerSample.toLong()
        require(blockAlignLong in 1L..0xFFFFL) { "blockAlign out of 16-bit WAV range: $blockAlignLong" }
        val blockAlign = blockAlignLong.toInt()

        val byteRate = sampleRateHz.toLong() * blockAlignLong
        require(byteRate in 1L..0xFFFFFFFFL) { "byteRate out of 32-bit WAV range: $byteRate" }
        val riffChunkSize = 36L + dataBytes

        val h = ByteArray(HEADER_SIZE_BYTES)
        // "RIFF"
        h[0] = 'R'.code.toByte()
        h[1] = 'I'.code.toByte()
        h[2] = 'F'.code.toByte()
        h[3] = 'F'.code.toByte()
        writeU32Le(h, 4, riffChunkSize)
        // "WAVE"
        h[8] = 'W'.code.toByte()
        h[9] = 'A'.code.toByte()
        h[10] = 'V'.code.toByte()
        h[11] = 'E'.code.toByte()
        // "fmt "
        h[12] = 'f'.code.toByte()
        h[13] = 'm'.code.toByte()
        h[14] = 't'.code.toByte()
        h[15] = ' '.code.toByte()
        writeU32Le(h, 16, 16L) // Subchunk1Size
        writeU16Le(h, 20, format.formatTag)
        writeU16Le(h, 22, channels)
        writeU32Le(h, 24, sampleRateHz.toLong())
        writeU32Le(h, 28, byteRate)
        writeU16Le(h, 32, blockAlign)
        writeU16Le(h, 34, format.bitsPerSample)
        // "data"
        h[36] = 'd'.code.toByte()
        h[37] = 'a'.code.toByte()
        h[38] = 't'.code.toByte()
        h[39] = 'a'.code.toByte()
        writeU32Le(h, 40, dataBytes)
        return h
    }

    private fun writeU16Le(dst: ByteArray, offset: Int, value: Int) {
        dst[offset] = (value and 0xFF).toByte()
        dst[offset + 1] = ((value ushr 8) and 0xFF).toByte()
    }

    private fun writeU32Le(dst: ByteArray, offset: Int, value: Long) {
        dst[offset] = (value and 0xFFL).toByte()
        dst[offset + 1] = ((value ushr 8) and 0xFFL).toByte()
        dst[offset + 2] = ((value ushr 16) and 0xFFL).toByte()
        dst[offset + 3] = ((value ushr 24) and 0xFFL).toByte()
    }
}

/**
 * Streaming RIFF/WAVE file writer that encodes normalized interleaved float32 frames
 * to [WavFormat.PCM_16] (default) or [WavFormat.PCM_24] and patches header chunk sizes on [close].
 */
class WavFileWriter(
    val file: File,
    val sampleRateHz: Int,
    val channels: Int,
    val format: WavFormat = WavFormat.PCM_16,
) : Closeable {

    private var out: BufferedOutputStream? = null
    private var byteScratch = ByteArray(0)
    private var closed = false

    var framesWritten: Long = 0L
        private set

    var dataBytesWritten: Long = 0L
        private set

    init {
        // Validate parameters and build header BEFORE creating/truncating the file.
        val initialHeader = WavHeader.build(sampleRateHz, channels, format, 0L)
        file.parentFile?.mkdirs()
        val fos = FileOutputStream(file)
        val bos = BufferedOutputStream(fos, 32 * 1024)
        try {
            bos.write(initialHeader)
        } catch (t: Throwable) {
            runCatching { bos.close() }
            throw t
        }
        out = bos
    }

    @Throws(IOException::class)
    fun writeFloatInterleaved(
        samples: FloatArray,
        frameCount: Int,
        offsetFloats: Int = 0,
    ) {
        if (closed) throw IOException("WavFileWriter is already closed")
        if (frameCount <= 0) return

        val sampleCountLong = frameCount.toLong() * channels.toLong()
        require(offsetFloats >= 0 && sampleCountLong <= samples.size.toLong() - offsetFloats.toLong()) {
            "Buffer slice [$offsetFloats..${offsetFloats.toLong() + sampleCountLong}) out of bounds (${samples.size})"
        }

        val bytesPerSample = format.bitsPerSample / 8
        val totalBytesLong = sampleCountLong * bytesPerSample.toLong()
        if (totalBytesLong > WavHeader.MAX_WAV_DATA_BYTES - dataBytesWritten) {
            throw IOException("WAV data size would exceed 32-bit RIFF 4 GiB limit")
        }
        require(totalBytesLong <= Int.MAX_VALUE.toLong()) {
            "Single WAV write exceeds Int.MAX_VALUE bytes ($totalBytesLong)"
        }

        val sampleCount = sampleCountLong.toInt()
        val totalBytes = totalBytesLong.toInt()
        if (byteScratch.size < totalBytes) {
            byteScratch = ByteArray(totalBytes)
        }

        when (format) {
            WavFormat.PCM_16 -> {
                var dstIdx = 0
                for (i in 0 until sampleCount) {
                    val raw = samples[offsetFloats + i]
                    val clamped = if (raw.isFinite()) raw.coerceIn(-1.0f, 1.0f) else 0.0f
                    val scaled = (clamped * 32768.0f).roundToInt().coerceIn(-32768, 32767)
                    byteScratch[dstIdx++] = (scaled and 0xFF).toByte()
                    byteScratch[dstIdx++] = ((scaled ushr 8) and 0xFF).toByte()
                }
            }
            WavFormat.PCM_24 -> {
                var dstIdx = 0
                for (i in 0 until sampleCount) {
                    val raw = samples[offsetFloats + i]
                    val clamped = if (raw.isFinite()) raw.coerceIn(-1.0f, 1.0f) else 0.0f
                    val scaled = (clamped.toDouble() * 8388608.0).roundToInt().coerceIn(-8388608, 8388607)
                    byteScratch[dstIdx++] = (scaled and 0xFF).toByte()
                    byteScratch[dstIdx++] = ((scaled ushr 8) and 0xFF).toByte()
                    byteScratch[dstIdx++] = ((scaled ushr 16) and 0xFF).toByte()
                }
            }
        }

        val stream = out ?: throw IOException("WavFileWriter stream is closed")
        stream.write(byteScratch, 0, totalBytes)
        framesWritten += frameCount.toLong()
        dataBytesWritten += totalBytesLong
    }

    override fun close() {
        if (closed) return
        closed = true

        val stream = out
        out = null
        try {
            stream?.flush()
        } finally {
            runCatching { stream?.close() }
        }

        // Patch final RIFF chunk size and data chunk size at byte offset 0.
        val finalHeader = WavHeader.build(sampleRateHz, channels, format, dataBytesWritten)
        RandomAccessFile(file, "rw").use { raf ->
            raf.seek(0L)
            raf.write(finalHeader)
        }
    }
}
