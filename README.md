# ToneX-UAC2-Android

Clean-room, unrooted Android userspace **USB Audio Class 2.0 (UAC2)** Host capture driver, built in **C++17 + vendored `libusb` v1.0.30** via Android NDK/CMake.

Primary target: **IK Multimedia TONEX Plug (`1963:00d5`)** on Qualcomm Snapdragon Android devices (e.g., Samsung Galaxy S23 Ultra `SM-S918B`), where Android's native `UsbAlsaManager` + Qualcomm AudioReach/PAL/AGM/GSL ADSP offload stalls on 44.1 kHz UAC2 capture.

---

## Project Structure

- **`:uac2-driver`** — Standalone Android library (`com.tonex.uac2`) containing:
  - `src/main/cpp/third_party/libusb/` — Vendored `libusb` v1.0.30 (LGPL-2.1), built as a shared library (`libusb1.0.so`) with `eventfd`, `timerfd`, and `CLOCK_MONOTONIC` condvars enabled for `arm64-v8a` and `armeabi-v7a` (16 KB ELF page aligned, LGPL-2.1 §6(b) compliant).
  - `src/main/cpp/uac2_descriptors.{h,cpp}` — Pure C++17 UAC2 descriptor parser, capture-path resolver, and JSON serializer.
  - `src/main/cpp/usb_context.{h,cpp}` — RAII `libusb_init_context(LIBUSB_OPTION_NO_DEVICE_DISCOVERY)` + `libusb_wrap_sys_device()` wrapper (preserves Android FD ownership).
  - `src/main/cpp/uac2_probe.{h,cpp}` & `jni_bridge.cpp` — Non-destructive UAC2 descriptor probe, per-interface kernel driver inspection, and optional Clock Source query (`GET_CUR`/`GET_RANGE`).
  - `src/main/kotlin/com/tonex/uac2/` — `Uac2UsbManager` (Android 14/15 explicit `PendingIntent` permission flow, attach/detach receivers, safe FD handoff), `NativeUac2Bridge`, and typed `Uac2ProbeReport` models.
- **`:sample-app`** — Minimal Material 3 verification APK (`com.tonex.uac2.sample`) for USB enumeration, permission grant, native UAC2 descriptor probing, and Copy/Share JSON export.

---

## Building & Testing

### 1. Host C++ Unit Tests (Linux/macOS/Windows with CMake)
Runs the pure C++17 UAC2 parser against a byte-accurate TONEX Plug (`1963:00d5`) topology fixture, Clock Selector / `S24_3LE` fixtures, and malformed descriptor safety tests:

```bash
cmake -S uac2-driver/src/main/cpp -B build-host-tests -DUAC2_BUILD_TESTS=ON
cmake --build build-host-tests
ctest --test-dir build-host-tests --output-on-failure
```

### 2. Android Library & Sample APK
Requires Android SDK (API 35), NDK `27.3.13750724`, and CMake `3.31.6`:

```bash
./gradlew :uac2-driver:assembleDebug :sample-app:assembleDebug
```

APK output:
`sample-app/build/outputs/apk/debug/sample-app-debug.apk`

---

## Deploying to Samsung Galaxy S23 Ultra (`SM-S918B`) via ADB over Wi-Fi

Because the TONEX Plug occupies the phone's USB-C port, deploy and inspect logs over Wi-Fi ADB:

```bash
# 1. With USB cable connected to PC:
adb tcpip 5555
adb shell ip route | awk '{print $9}'

# 2. Unplug PC USB cable, connect over Wi-Fi:
adb connect <phone-ip>:5555

# 3. Install and launch the Milestone 0 probe APK:
./gradlew :sample-app:installDebug
adb shell am start -n com.tonex.uac2.sample/.MainActivity

# 4. Watch native + Kotlin logs while plugging in TONEX Plug:
adb logcat -s Uac2Native Uac2UsbManager ToneXUac2Sample
```

In the app:
1. Plug in the **TONEX Plug (`1963:00d5`)** via USB-C.
2. Tap **Probe Device** (grant the Android USB permission dialog when prompted).
3. Verify the parsed UAC2 summary matches Interface `2` (AC, Clock Source `7`, Feature Unit `2`) and Interface `3` alt `1` (AS IN, EP `0x84`, `wMaxPacketSize=56`, `bInterval=1`, `2 ch / subslot=4 / 24-bit`).
4. Optionally toggle **Temp-detach AC interface to query Clock** to read live `CS_SAM_FREQ_CONTROL` (`GET_CUR`/`GET_RANGE`) and `CS_CLOCK_VALID_CONTROL`.
5. Tap **Copy JSON** or **Share JSON** to export the probe report.

---

## License Notes

- Project code: clean-room implementation.
- Vendored `libusb` v1.0.30 (`uac2-driver/src/main/cpp/third_party/libusb/`): GNU Lesser General Public License v2.1 (`COPYING`).
