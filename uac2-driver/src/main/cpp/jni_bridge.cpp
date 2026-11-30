#include "uac2_descriptors.h"
#include "uac2_probe.h"
#include "usb_context.h"

#include <exception>
#include <jni.h>
#include <string>
#include <vector>

namespace {

jstring makeErrorJsonString(JNIEnv* env, const std::string& message) {
    tonex::uac2::Uac2ProbeResult err;
    err.ok = false;
    err.errorMessage = message;
    err.libusbVersion = tonex::uac2::UsbContext::libusbVersionString();
    const std::string json = tonex::uac2::toJson(err);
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
        std::vector<uint8_t> fallbackBytes;
        if (rawDescriptors != nullptr) {
            const jsize len = env->GetArrayLength(rawDescriptors);
            if (len > 0) {
                fallbackBytes.resize(static_cast<size_t>(len));
                env->GetByteArrayRegion(
                    rawDescriptors,
                    0,
                    len,
                    reinterpret_cast<jbyte*>(fallbackBytes.data()));
                if (env->ExceptionCheck()) {
                    env->ExceptionClear();
                    fallbackBytes.clear();
                }
            }
        }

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
        return makeErrorJsonString(env, std::string("Native exception: ") + e.what());
    } catch (...) {
        return makeErrorJsonString(env, "Unknown native exception during UAC2 probe");
    }
}

} // extern "C"
