#include "uac2_capture.h"
#include "uac2_descriptors.h"
#include "uac2_probe.h"
#include "usb_context.h"

#include <algorithm>
#include <cstdint>
#include <exception>
#include <jni.h>
#include <memory>
#include <mutex>
#include <string>
#include <unordered_map>
#include <vector>

namespace {

constexpr jsize kLegacyCaptureStatsFieldCount = 12;
constexpr jsize kCaptureStatsFieldCount = 24;
constexpr size_t kJniReadChunkFloats = 2048; // 8 KB stack buffer (zero heap alloc per read/write)

std::mutex gSessionsMutex;
jlong gNextSessionId = 1;
std::unordered_map<jlong, std::shared_ptr<tonex::uac2::Uac2CaptureSession>> gSessions;

jlong registerSession(std::shared_ptr<tonex::uac2::Uac2CaptureSession> session) {
    std::lock_guard<std::mutex> lock(gSessionsMutex);
    const jlong id = gNextSessionId++;
    gSessions.emplace(id, std::move(session));
    return id;
}

std::shared_ptr<tonex::uac2::Uac2CaptureSession> findSession(jlong handle) {
    if (handle <= 0) {
        return nullptr;
    }
    std::lock_guard<std::mutex> lock(gSessionsMutex);
    auto it = gSessions.find(handle);
    return (it != gSessions.end()) ? it->second : nullptr;
}

std::shared_ptr<tonex::uac2::Uac2CaptureSession> removeSession(jlong handle) {
    if (handle <= 0) {
        return nullptr;
    }
    std::lock_guard<std::mutex> lock(gSessionsMutex);
    auto it = gSessions.find(handle);
    if (it == gSessions.end()) {
        return nullptr;
    }
    auto session = std::move(it->second);
    gSessions.erase(it);
    return session;
}

std::vector<uint8_t> copyByteArray(JNIEnv* env, jbyteArray array) {
    std::vector<uint8_t> out;
    if (array == nullptr) {
        return out;
    }
    const jsize len = env->GetArrayLength(array);
    if (len > 0) {
        out.resize(static_cast<size_t>(len));
        env->GetByteArrayRegion(array, 0, len, reinterpret_cast<jbyte*>(out.data()));
        if (env->ExceptionCheck()) {
            env->ExceptionClear();
            out.clear();
        }
    }
    return out;
}

jstring makeProbeErrorJsonString(JNIEnv* env, const std::string& message) {
    tonex::uac2::Uac2ProbeResult err;
    err.ok = false;
    err.errorMessage = message;
    err.libusbVersion = tonex::uac2::UsbContext::libusbVersionString();
    const std::string json = tonex::uac2::toJson(err);
    return env->NewStringUTF(json.c_str());
}

jstring makeCaptureErrorJsonString(JNIEnv* env, const std::string& message) {
    tonex::uac2::Uac2CaptureStreamInfo err;
    err.ok = false;
    err.errorMessage = message;
    const std::string json = tonex::uac2::toCaptureStartJson(err, 0);
    return env->NewStringUTF(json.c_str());
}

} // namespace

extern "C" {

JNIEXPORT jstring JNICALL
Java_com_tonex_uac2_NativeUac2Bridge_nativeGetLibusbVersion(JNIEnv* env, jclass /*clazz*/) {
    try {
        const std::string version = tonex::uac2::UsbContext::libusbVersionString();
        return env->NewStringUTF(version.c_str());
    } catch (...) {
        return env->NewStringUTF("unknown");
    }
}

JNIEXPORT jstring JNICALL
Java_com_tonex_uac2_NativeUac2Bridge_nativeProbeDevice(
    JNIEnv* env,
    jclass /*clazz*/,
    jint fd,
    jint vid,
    jint pid,
    jbyteArray rawDescriptors,
    jboolean allowTemporaryDetachForClockQuery) {
    try {
        const std::vector<uint8_t> fallbackBytes = copyByteArray(env, rawDescriptors);

        const tonex::uac2::Uac2ProbeResult result = tonex::uac2::probeWrappedDevice(
            static_cast<int>(fd),
            static_cast<int>(vid),
            static_cast<int>(pid),
            fallbackBytes.empty() ? nullptr : fallbackBytes.data(),
            fallbackBytes.size(),
            allowTemporaryDetachForClockQuery == JNI_TRUE);

        const std::string json = tonex::uac2::toJson(result);
        return env->NewStringUTF(json.c_str());
    } catch (const std::exception& e) {
        return makeProbeErrorJsonString(env, std::string("Native exception: ") + e.what());
    } catch (...) {
        return makeProbeErrorJsonString(env, "Unknown native exception during UAC2 probe");
    }
}

JNIEXPORT jstring JNICALL
Java_com_tonex_uac2_NativeUac2Bridge_nativeStartCapture(
    JNIEnv* env,
    jclass /*clazz*/,
    jint fd,
    jint vid,
    jint pid,
    jbyteArray rawDescriptors,
    jint requestedSampleRateHz,
    jint numUrbs,
    jint packetsPerUrb,
    jint ringCapacityFrames,
    jboolean enablePlayback,
    jint playbackRingCapacityFrames,
    jint playbackNumUrbs) {
    try {
        const std::vector<uint8_t> fallbackBytes = copyByteArray(env, rawDescriptors);

        tonex::uac2::Uac2CaptureConfig cfg;
        cfg.requestedSampleRateHz = requestedSampleRateHz > 0
            ? static_cast<uint32_t>(requestedSampleRateHz)
            : 0u;
        cfg.numUrbs = numUrbs > 0 ? static_cast<uint32_t>(numUrbs) : 12u;
        cfg.packetsPerUrb = packetsPerUrb > 0 ? static_cast<uint32_t>(packetsPerUrb) : 0u;
        cfg.ringCapacityFrames = ringCapacityFrames > 0
            ? static_cast<uint32_t>(ringCapacityFrames)
            : 16384u;
        cfg.enablePlayback = (enablePlayback == JNI_TRUE);
        cfg.playbackRingCapacityFrames = playbackRingCapacityFrames > 0
            ? static_cast<uint32_t>(playbackRingCapacityFrames)
            : 16384u;
        cfg.playbackNumUrbs = playbackNumUrbs > 0
            ? static_cast<uint32_t>(playbackNumUrbs)
            : 0u;

        auto session = std::make_shared<tonex::uac2::Uac2CaptureSession>();
        const tonex::uac2::Uac2CaptureStreamInfo info = session->start(
            static_cast<int>(fd),
            static_cast<int>(vid),
            static_cast<int>(pid),
            fallbackBytes.empty() ? nullptr : fallbackBytes.data(),
            fallbackBytes.size(),
            cfg);

        if (!info.ok) {
            const std::string json = tonex::uac2::toCaptureStartJson(info, 0);
            return env->NewStringUTF(json.c_str());
        }

        const jlong handle = registerSession(std::move(session));
        const std::string json = tonex::uac2::toCaptureStartJson(info, static_cast<int64_t>(handle));
        jstring resultStr = env->NewStringUTF(json.c_str());
        if (resultStr == nullptr || env->ExceptionCheck()) {
            auto leaked = removeSession(handle);
            if (leaked) {
                leaked->stop();
            }
            return nullptr;
        }
        return resultStr;
    } catch (const std::exception& e) {
        return makeCaptureErrorJsonString(env, std::string("Native exception: ") + e.what());
    } catch (...) {
        return makeCaptureErrorJsonString(env, "Unknown native exception starting UAC2 capture");
    }
}

JNIEXPORT jint JNICALL
Java_com_tonex_uac2_NativeUac2Bridge_nativeReadSamples(
    JNIEnv* env,
    jclass /*clazz*/,
    jlong sessionHandle,
    jfloatArray outBuffer,
    jint offsetFloats,
    jint maxFrames) {
    try {
        if (outBuffer == nullptr || offsetFloats < 0 || maxFrames < 0) {
            return -1;
        }

        auto session = findSession(sessionHandle);
        if (!session) {
            return -1;
        }

        const uint8_t channels = session->channels();
        if (channels == 0 || maxFrames == 0) {
            return 0;
        }

        const jsize arrayLen = env->GetArrayLength(outBuffer);
        if (offsetFloats >= arrayLen) {
            return 0;
        }

        const size_t availFloats = static_cast<size_t>(arrayLen - offsetFloats);
        const size_t maxFitFrames = availFloats / static_cast<size_t>(channels);
        const size_t targetFrames = std::min(static_cast<size_t>(maxFrames), maxFitFrames);
        if (targetFrames == 0) {
            return 0;
        }

        float tmp[kJniReadChunkFloats];
        const size_t chunkMaxFrames = kJniReadChunkFloats / static_cast<size_t>(channels);
        if (chunkMaxFrames == 0) {
            return 0;
        }

        size_t totalFramesRead = 0;
        jsize dstOffset = offsetFloats;

        while (totalFramesRead < targetFrames) {
            const size_t wantFrames = std::min(targetFrames - totalFramesRead, chunkMaxFrames);
            const size_t gotFrames = session->readSamples(tmp, wantFrames);
            if (gotFrames == 0) {
                break;
            }
            const jsize gotFloats = static_cast<jsize>(gotFrames * static_cast<size_t>(channels));
            env->SetFloatArrayRegion(outBuffer, dstOffset, gotFloats, tmp);
            if (env->ExceptionCheck()) {
                env->ExceptionClear();
                return -1;
            }
            dstOffset += gotFloats;
            totalFramesRead += gotFrames;
            if (gotFrames < wantFrames) {
                break;
            }
        }

        return static_cast<jint>(totalFramesRead);
    } catch (...) {
        return -1;
    }
}

JNIEXPORT jint JNICALL
Java_com_tonex_uac2_NativeUac2Bridge_nativeWritePlaybackSamples(
    JNIEnv* env,
    jclass /*clazz*/,
    jlong sessionHandle,
    jfloatArray floatBuffer,
    jint offsetFloats,
    jint numFrames) {
    try {
        if (offsetFloats < 0 || numFrames < 0) {
            return -1;
        }

        auto session = findSession(sessionHandle);
        if (!session) {
            return -1;
        }
        if (!session->isPlaybackEnabled()) {
            return 0;
        }

        // Clean end-of-playback marker when numFrames == 0 (floatBuffer may be null or empty)
        if (numFrames == 0) {
            session->writePlaybackSamples(nullptr, 0u);
            return 0;
        }

        if (session->isStoppedOrDisconnected()) {
            return -1;
        }

        if (floatBuffer == nullptr) {
            return -1;
        }

        const uint8_t channels = session->playbackChannels();
        if (channels == 0) {
            return 0;
        }

        const jsize arrayLen = env->GetArrayLength(floatBuffer);
        if (offsetFloats >= arrayLen) {
            return 0;
        }

        const size_t availFloats = static_cast<size_t>(arrayLen - offsetFloats);
        const size_t maxFitFrames = availFloats / static_cast<size_t>(channels);
        const size_t targetFrames = std::min(static_cast<size_t>(numFrames), maxFitFrames);
        if (targetFrames == 0) {
            return 0;
        }

        float tmp[kJniReadChunkFloats];
        const size_t chunkMaxFrames = kJniReadChunkFloats / static_cast<size_t>(channels);
        if (chunkMaxFrames == 0) {
            return 0;
        }

        size_t totalFramesWritten = 0;
        jsize srcOffset = offsetFloats;

        while (totalFramesWritten < targetFrames) {
            const size_t wantFrames = std::min(targetFrames - totalFramesWritten, chunkMaxFrames);
            const jsize wantFloats = static_cast<jsize>(wantFrames * static_cast<size_t>(channels));
            env->GetFloatArrayRegion(floatBuffer, srcOffset, wantFloats, tmp);
            if (env->ExceptionCheck()) {
                env->ExceptionClear();
                return -1;
            }
            const size_t wroteFrames = session->writePlaybackSamples(tmp, wantFrames);
            if (wroteFrames == 0) {
                if (totalFramesWritten == 0 && session->isStoppedOrDisconnected()) {
                    return -1;
                }
                break;
            }
            srcOffset += static_cast<jsize>(wroteFrames * static_cast<size_t>(channels));
            totalFramesWritten += wroteFrames;
            if (wroteFrames < wantFrames) {
                break;
            }
        }

        return static_cast<jint>(totalFramesWritten);
    } catch (...) {
        return -1;
    }
}

JNIEXPORT jboolean JNICALL
Java_com_tonex_uac2_NativeUac2Bridge_nativeGetCaptureStats(
    JNIEnv* env,
    jclass /*clazz*/,
    jlong sessionHandle,
    jlongArray outStats) {
    try {
        if (outStats == nullptr) {
            return JNI_FALSE;
        }
        const jsize arrayLen = env->GetArrayLength(outStats);
        if (arrayLen < kLegacyCaptureStatsFieldCount) {
            return JNI_FALSE;
        }

        auto session = findSession(sessionHandle);
        if (!session) {
            return JNI_FALSE;
        }

        const tonex::uac2::Uac2CaptureStats s = session->getStats();
        jlong vals[kCaptureStatsFieldCount] = {
            static_cast<jlong>(s.totalFramesCaptured),
            static_cast<jlong>(s.totalPacketsOk),
            static_cast<jlong>(s.totalPacketsEmpty),
            static_cast<jlong>(s.totalPacketErrors),
            static_cast<jlong>(s.totalTransferErrors),
            static_cast<jlong>(s.ringOverruns),
            static_cast<jlong>(s.ringDroppedFrames),
            static_cast<jlong>(s.ringAvailableFrames),
            static_cast<jlong>(s.inFlightUrbs),
            static_cast<jlong>(s.running ? 1 : 0),
            static_cast<jlong>(s.disconnected ? 1 : 0),
            static_cast<jlong>(s.lastErrorCode),
            static_cast<jlong>(s.playbackEnabled ? 1 : 0),
            static_cast<jlong>(s.playbackFramesWritten),
            static_cast<jlong>(s.playbackUnderruns),
            static_cast<jlong>(s.playbackRingAvailableFrames),
            static_cast<jlong>(s.feedbackRateMilliHz),
            static_cast<jlong>(s.playbackPacketsOk),
            static_cast<jlong>(s.playbackPacketErrors),
            static_cast<jlong>(s.feedbackPacketsOk),
            static_cast<jlong>(s.monitorActive ? 1 : 0),
            static_cast<jlong>(s.monitorSampleRateHz),
            static_cast<jlong>(s.monitorUnderruns),
            static_cast<jlong>(s.monitorLatencyMicros),
        };

        const jsize copyCount = std::min(arrayLen, kCaptureStatsFieldCount);
        env->SetLongArrayRegion(outStats, 0, copyCount, vals);
        if (env->ExceptionCheck()) {
            env->ExceptionClear();
            return JNI_FALSE;
        }
        return JNI_TRUE;
    } catch (...) {
        return JNI_FALSE;
    }
}

JNIEXPORT jboolean JNICALL
Java_com_tonex_uac2_NativeUac2Bridge_nativeStartAudioMonitor(
    JNIEnv* /*env*/,
    jclass /*clazz*/,
    jlong sessionHandle,
    jint outputDeviceId,
    jfloat gain) {
    try {
        auto session = findSession(sessionHandle);
        if (!session) {
            return JNI_FALSE;
        }
        return session->startAudioMonitor(static_cast<int32_t>(outputDeviceId), static_cast<float>(gain))
            ? JNI_TRUE
            : JNI_FALSE;
    } catch (...) {
        return JNI_FALSE;
    }
}

JNIEXPORT void JNICALL
Java_com_tonex_uac2_NativeUac2Bridge_nativeStopAudioMonitor(
    JNIEnv* /*env*/,
    jclass /*clazz*/,
    jlong sessionHandle) {
    try {
        auto session = findSession(sessionHandle);
        if (session) {
            session->stopAudioMonitor();
        }
    } catch (...) {
        // Never allow C++ exceptions to unwind across JNI boundary.
    }
}

JNIEXPORT void JNICALL
Java_com_tonex_uac2_NativeUac2Bridge_nativeSetAudioMonitorGain(
    JNIEnv* /*env*/,
    jclass /*clazz*/,
    jlong sessionHandle,
    jfloat gain) {
    try {
        auto session = findSession(sessionHandle);
        if (session) {
            session->setAudioMonitorGain(static_cast<float>(gain));
        }
    } catch (...) {
        // Never allow C++ exceptions to unwind across JNI boundary.
    }
}

JNIEXPORT jstring JNICALL
Java_com_tonex_uac2_NativeUac2Bridge_nativeGetHardwareMixerInfo(
    JNIEnv* env,
    jclass /*clazz*/,
    jlong sessionHandle) {
    try {
        auto session = findSession(sessionHandle);
        if (!session) {
            const tonex::uac2::Uac2HardwareMixerInfo empty;
            const std::string json = tonex::uac2::toHardwareMixerJson(empty);
            return env->NewStringUTF(json.c_str());
        }
        const tonex::uac2::Uac2HardwareMixerInfo info = session->getHardwareMixerInfo();
        const std::string json = tonex::uac2::toHardwareMixerJson(info);
        return env->NewStringUTF(json.c_str());
    } catch (...) {
        const tonex::uac2::Uac2HardwareMixerInfo empty;
        const std::string json = tonex::uac2::toHardwareMixerJson(empty);
        return env->NewStringUTF(json.c_str());
    }
}

JNIEXPORT jboolean JNICALL
Java_com_tonex_uac2_NativeUac2Bridge_nativeSetCaptureMute(
    JNIEnv* /*env*/,
    jclass /*clazz*/,
    jlong sessionHandle,
    jboolean muted) {
    try {
        auto session = findSession(sessionHandle);
        if (!session) {
            return JNI_FALSE;
        }
        return session->setCaptureMute(muted == JNI_TRUE) ? JNI_TRUE : JNI_FALSE;
    } catch (...) {
        return JNI_FALSE;
    }
}

JNIEXPORT jboolean JNICALL
Java_com_tonex_uac2_NativeUac2Bridge_nativeSetCaptureVolumeDb(
    JNIEnv* /*env*/,
    jclass /*clazz*/,
    jlong sessionHandle,
    jfloat volumeDb) {
    try {
        auto session = findSession(sessionHandle);
        if (!session) {
            return JNI_FALSE;
        }
        return session->setCaptureVolumeDb(static_cast<float>(volumeDb)) ? JNI_TRUE : JNI_FALSE;
    } catch (...) {
        return JNI_FALSE;
    }
}

JNIEXPORT jboolean JNICALL
Java_com_tonex_uac2_NativeUac2Bridge_nativeSetPlaybackMute(
    JNIEnv* /*env*/,
    jclass /*clazz*/,
    jlong sessionHandle,
    jboolean muted) {
    try {
        auto session = findSession(sessionHandle);
        if (!session) {
            return JNI_FALSE;
        }
        return session->setPlaybackMute(muted == JNI_TRUE) ? JNI_TRUE : JNI_FALSE;
    } catch (...) {
        return JNI_FALSE;
    }
}

JNIEXPORT jboolean JNICALL
Java_com_tonex_uac2_NativeUac2Bridge_nativeSetPlaybackVolumeDb(
    JNIEnv* /*env*/,
    jclass /*clazz*/,
    jlong sessionHandle,
    jfloat volumeDb) {
    try {
        auto session = findSession(sessionHandle);
        if (!session) {
            return JNI_FALSE;
        }
        return session->setPlaybackVolumeDb(static_cast<float>(volumeDb)) ? JNI_TRUE : JNI_FALSE;
    } catch (...) {
        return JNI_FALSE;
    }
}

JNIEXPORT void JNICALL
Java_com_tonex_uac2_NativeUac2Bridge_nativeStopCapture(
    JNIEnv* /*env*/,
    jclass /*clazz*/,
    jlong sessionHandle) {
    try {
        auto session = removeSession(sessionHandle);
        if (session) {
            session->stop();
        }
    } catch (...) {
        // Never allow C++ exceptions to unwind across JNI boundary.
    }
}

} // extern "C"
