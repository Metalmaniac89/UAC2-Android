#include "uac2_descriptors.h"
#include "uac2_probe.h"
#include "usb_context.h"

#include <jni.h>
#include <string>
#include <vector>

extern "C" {

JNIEXPORT jstring JNICALL
Java_com_tonex_uac2_NativeUac2Bridge_nativeGetLibusbVersion(JNIEnv* env, jclass /*clazz*/) {
    const std::string version = tonex::uac2::UsbContext::libusbVersionString();
    return env->NewStringUTF(version.c_str());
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
    std::vector<uint8_t> fallbackBytes;
    if (rawDescriptors != nullptr) {
        const jsize len = env->GetArrayLength(rawDescriptors);
        if (len > 0) {
            jbyte* elems = env->GetByteArrayElements(rawDescriptors, nullptr);
            if (elems != nullptr) {
                fallbackBytes.assign(
                    reinterpret_cast<const uint8_t*>(elems),
                    reinterpret_cast<const uint8_t*>(elems) + static_cast<size_t>(len));
                env->ReleaseByteArrayElements(rawDescriptors, elems, JNI_ABORT);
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
}

} // extern "C"
