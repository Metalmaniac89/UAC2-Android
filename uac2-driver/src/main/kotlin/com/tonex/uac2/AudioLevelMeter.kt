package com.tonex.uac2

import kotlin.math.abs
import kotlin.math.log10
import kotlin.math.sqrt

data class StereoAudioLevels(
    val leftRmsDb: Float,
    val rightRmsDb: Float,
    val leftPeakDb: Float,
    val rightPeakDb: Float,
    val leftLinearPeak: Float,
    val rightLinearPeak: Float,
) {
    companion object {
        const val MIN_DB = -96.0f
        val SILENT = StereoAudioLevels(MIN_DB, MIN_DB, MIN_DB, MIN_DB, 0f, 0f)
    }
}

object AudioLevelMeter {
    private const val MIN_LINEAR = 1.5848932e-5f // 10^(-96 / 20)

    /**
     * Reusable zero-allocation accumulator for measuring stereo L/R RMS & Peak across
     * multiple interleaved float32 chunks within a single UI tick.
     */
    class StereoAccumulator {
        private var frameTotal: Long = 0L
        private var sumSqL: Double = 0.0
        private var sumSqR: Double = 0.0
        private var peakL: Float = 0.0f
        private var peakR: Float = 0.0f

        val framesAccumulated: Long
            get() = frameTotal

        fun reset() {
            frameTotal = 0L
            sumSqL = 0.0
            sumSqR = 0.0
            peakL = 0.0f
            peakR = 0.0f
        }

        fun addInterleaved(
            samples: FloatArray,
            frameCount: Int,
            channels: Int,
            offsetFloats: Int = 0,
        ) {
            if (frameCount <= 0 || channels <= 0) return
            val neededLong = frameCount.toLong() * channels.toLong()
            if (offsetFloats < 0 || neededLong > samples.size.toLong() - offsetFloats.toLong()) {
                return
            }

            var idx = offsetFloats
            if (channels == 1) {
                for (f in 0 until frameCount) {
                    val raw = samples[idx++]
                    val s = if (raw.isFinite()) raw else 0.0f
                    val a = abs(s)
                    if (a > peakL) peakL = a
                    sumSqL += s.toDouble() * s.toDouble()
                }
                peakR = peakL
                sumSqR = sumSqL
            } else {
                for (f in 0 until frameCount) {
                    val rawL = samples[idx]
                    val rawR = samples[idx + 1]
                    val l = if (rawL.isFinite()) rawL else 0.0f
                    val r = if (rawR.isFinite()) rawR else 0.0f
                    val al = abs(l)
                    val ar = abs(r)
                    if (al > peakL) peakL = al
                    if (ar > peakR) peakR = ar
                    sumSqL += l.toDouble() * l.toDouble()
                    sumSqR += r.toDouble() * r.toDouble()
                    idx += channels
                }
            }
            frameTotal += frameCount.toLong()
        }

        fun snapshot(): StereoAudioLevels {
            if (frameTotal <= 0L) {
                return StereoAudioLevels.SILENT
            }
            val rmsL = sqrt(sumSqL / frameTotal.toDouble()).toFloat()
            val rmsR = sqrt(sumSqR / frameTotal.toDouble()).toFloat()
            return StereoAudioLevels(
                leftRmsDb = linearToDb(rmsL),
                rightRmsDb = linearToDb(rmsR),
                leftPeakDb = linearToDb(peakL),
                rightPeakDb = linearToDb(peakR),
                leftLinearPeak = peakL,
                rightLinearPeak = peakR,
            )
        }
    }

    fun linearToDb(linear: Float): Float {
        if (!linear.isFinite() || linear <= MIN_LINEAR) {
            return StereoAudioLevels.MIN_DB
        }
        return (20.0 * log10(linear.toDouble())).toFloat().coerceIn(StereoAudioLevels.MIN_DB, 0.0f)
    }

    /**
     * Computes instantaneous stereo L/R RMS & peak levels from an interleaved float32 buffer.
     * Non-finite samples (NaN/Infinity) are treated as 0.0 so a single bad sample cannot poison
     * the buffer reading. For mono input (`channels == 1`), mirrors mono onto both L and R.
     */
    fun measureInterleaved(
        samples: FloatArray,
        frameCount: Int,
        channels: Int,
        offsetFloats: Int = 0,
    ): StereoAudioLevels {
        if (frameCount <= 0 || channels <= 0) {
            return StereoAudioLevels.SILENT
        }
        val neededLong = frameCount.toLong() * channels.toLong()
        if (offsetFloats < 0 || neededLong > samples.size.toLong() - offsetFloats.toLong()) {
            return StereoAudioLevels.SILENT
        }
        val acc = StereoAccumulator()
        acc.addInterleaved(samples, frameCount, channels, offsetFloats)
        return acc.snapshot()
    }
}
