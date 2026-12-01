package com.tonex.uac2

import kotlin.math.PI
import kotlin.math.abs
import kotlin.math.cos
import kotlin.math.min
import kotlin.math.sin

/**
 * Pure-Kotlin zero-allocation streaming 8-tap Blackman-windowed sinc resampler for converting
 * external backing tracks (e.g., 48 kHz / 96 kHz / 22.05 kHz WAV or MP3/M4A/FLAC) to the
 * TONEX Plug USB audio clock rate (typically 44.1 kHz).
 *
 * - Exact passthrough with zero DSP overhead when [srcSampleRateHz] == [dstSampleRateHz].
 * - Exact unity DC gain across all fractional phases (`sum(h) == 1.0`).
 * - Anti-aliasing cutoff automatically scales inversely with ratio when downsampling.
 * - 100% pure JVM / Kotlin testable without native dependencies.
 */
class PcmStreamingResampler(
    val srcSampleRateHz: Int,
    val dstSampleRateHz: Int,
    val channels: Int = 2,
) {
    init {
        require(srcSampleRateHz > 0) { "srcSampleRateHz must be > 0, got $srcSampleRateHz" }
        require(dstSampleRateHz > 0) { "dstSampleRateHz must be > 0, got $dstSampleRateHz" }
        require(channels in 1..MAX_CHANNELS) { "channels must be in 1..$MAX_CHANNELS, got $channels" }
    }

    val isPassthrough: Boolean = (srcSampleRateHz == dstSampleRateHz)
    val ratio: Double = srcSampleRateHz.toDouble() / dstSampleRateHz.toDouble()

    private val kernelLut: FloatArray = if (isPassthrough) FloatArray(0) else buildKernelLut(ratio)
    private val staging = FloatArray(STAGING_CAPACITY_FRAMES * channels)
    private var stagingFrames = LOOKBACK_FRAMES
    private var readPos = LOOKBACK_FRAMES.toDouble()
    private val coeffs = FloatArray(TAPS)

    data class ProcessResult(
        val consumedInFrames: Int,
        val producedOutFrames: Int,
    )

    fun reset() {
        staging.fill(0.0f)
        stagingFrames = LOOKBACK_FRAMES
        readPos = LOOKBACK_FRAMES.toDouble()
    }

    /**
     * Resamples up to [inFrames] interleaved frames from [inInterleaved] into [outInterleaved]
     * (capacity up to [maxOutFrames]). Maintains fractional phase continuity across chunk calls.
     */
    fun processBlock(
        inInterleaved: FloatArray,
        inFrames: Int,
        outInterleaved: FloatArray,
        maxOutFrames: Int,
        inOffsetFloats: Int = 0,
        outOffsetFloats: Int = 0,
    ): ProcessResult {
        if (maxOutFrames <= 0 || inFrames < 0 ||
            inOffsetFloats < 0 || outOffsetFloats < 0 ||
            inOffsetFloats > inInterleaved.size || outOffsetFloats > outInterleaved.size
        ) {
            return ProcessResult(0, 0)
        }

        if (isPassthrough) {
            val availIn = min(inFrames, (inInterleaved.size - inOffsetFloats) / channels).coerceAtLeast(0)
            val availOut = min(maxOutFrames, (outInterleaved.size - outOffsetFloats) / channels).coerceAtLeast(0)
            val count = min(availIn, availOut)
            if (count > 0) {
                System.arraycopy(
                    inInterleaved,
                    inOffsetFloats,
                    outInterleaved,
                    outOffsetFloats,
                    count * channels,
                )
            }
            return ProcessResult(count, count)
        }

        val safeInFrames = min(inFrames, (inInterleaved.size - inOffsetFloats) / channels).coerceAtLeast(0)
        val safeMaxOut = min(maxOutFrames, (outInterleaved.size - outOffsetFloats) / channels).coerceAtLeast(0)
        var consumed = 0
        var produced = 0

        while (produced < safeMaxOut) {
            val curIdx = readPos.toInt()
            if (curIdx + LOOKAHEAD_FRAMES >= stagingFrames) {
                compactStaging()
                val freeFrames = (STAGING_CAPACITY_FRAMES - stagingFrames).coerceAtLeast(0)
                val availIn = safeInFrames - consumed
                val toCopy = min(freeFrames, availIn)
                if (toCopy > 0) {
                    System.arraycopy(
                        inInterleaved,
                        inOffsetFloats + consumed * channels,
                        staging,
                        stagingFrames * channels,
                        toCopy * channels,
                    )
                    stagingFrames += toCopy
                    consumed += toCopy
                }
            }

            val idx = readPos.toInt()
            if (idx + LOOKAHEAD_FRAMES >= stagingFrames) {
                break
            }

            val frac = readPos - idx.toDouble()
            interpolateFrame(idx, frac, outInterleaved, outOffsetFloats + produced * channels)
            readPos += ratio
            produced++
        }

        if (readPos.toInt() >= 256) {
            compactStaging()
        }

        return ProcessResult(consumed, produced)
    }

    /**
     * Flushes trailing lookahead frames at end-of-stream by feeding [LOOKAHEAD_FRAMES] zero frames.
     */
    fun flush(outInterleaved: FloatArray, maxOutFrames: Int, outOffsetFloats: Int = 0): Int {
        if (isPassthrough || maxOutFrames <= 0) return 0
        val zeros = FloatArray(LOOKAHEAD_FRAMES * channels)
        return processBlock(
            inInterleaved = zeros,
            inFrames = LOOKAHEAD_FRAMES,
            outInterleaved = outInterleaved,
            maxOutFrames = maxOutFrames,
            outOffsetFloats = outOffsetFloats,
        ).producedOutFrames
    }

    private fun compactStaging() {
        val idx = readPos.toInt()
        if (idx <= LOOKBACK_FRAMES) return
        val drop = min(idx - LOOKBACK_FRAMES, stagingFrames)
        if (drop <= 0) return
        val remaining = stagingFrames - drop
        if (remaining > 0) {
            System.arraycopy(
                staging,
                drop * channels,
                staging,
                0,
                remaining * channels,
            )
        }
        stagingFrames = remaining
        readPos -= drop.toDouble()
    }

    private fun interpolateFrame(idx: Int, frac: Double, out: FloatArray, outBase: Int) {
        val phasePos = frac.coerceIn(0.0, 0.999999999) * NUM_PHASES.toDouble()
        val p0 = min(phasePos.toInt(), NUM_PHASES - 1)
        val alpha = (phasePos - p0.toDouble()).toFloat()

        val row0 = p0 * TAPS
        val row1 = row0 + TAPS
        for (t in 0 until TAPS) {
            val c0 = kernelLut[row0 + t]
            val c1 = kernelLut[row1 + t]
            coeffs[t] = c0 + alpha * (c1 - c0)
        }

        val baseFrame = idx - LOOKBACK_FRAMES
        val baseSample = baseFrame * channels
        for (c in 0 until channels) {
            var acc = 0.0f
            for (t in 0 until TAPS) {
                acc += coeffs[t] * staging[baseSample + t * channels + c]
            }
            out[outBase + c] = if (acc.isFinite()) acc.coerceIn(-1.0f, 1.0f) else 0.0f
        }
    }

    companion object {
        const val TAPS = 8
        const val LOOKBACK_FRAMES = 3
        const val LOOKAHEAD_FRAMES = 4
        const val NUM_PHASES = 256
        const val MAX_CHANNELS = 8
        const val STAGING_CAPACITY_FRAMES = 1024

        private fun sinc(x: Double): Double {
            if (abs(x) < 1e-12) return 1.0
            val pix = PI * x
            return sin(pix) / pix
        }

        private fun buildKernelLut(ratio: Double): FloatArray {
            val lut = FloatArray((NUM_PHASES + 1) * TAPS)
            val fc = (if (ratio > 1.0) (0.90 / ratio) else 0.92).coerceIn(0.10, 0.95)
            val row = DoubleArray(TAPS)

            for (p in 0..NUM_PHASES) {
                val frac = p.toDouble() / NUM_PHASES.toDouble()
                var sum = 0.0
                for (t in 0 until TAPS) {
                    val x = (t - LOOKBACK_FRAMES).toDouble() - frac
                    val u = ((x + 4.0) / TAPS.toDouble()).coerceIn(0.0, 1.0)
                    val win = 0.42 - 0.5 * cos(2.0 * PI * u) + 0.08 * cos(4.0 * PI * u)
                    val h = sinc(fc * x) * win
                    row[t] = h
                    sum += h
                }
                val invSum = if (abs(sum) > 1e-12) 1.0 / sum else 1.0
                val dstOff = p * TAPS
                for (t in 0 until TAPS) {
                    lut[dstOff + t] = (row[t] * invSum).toFloat()
                }
            }
            return lut
        }
    }
}
