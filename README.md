# ToneX-UAC2-Android

Clean-room, unrooted Android userspace **USB Audio Class 2.0 (UAC2)** Host capture driver, built in **C++17 + vendored `libusb` v1.0.30** via Android NDK/CMake.

Primary target: **IK Multimedia TONEX Plug (`1963:00d5`, `bcdDevice=0x0104`)** on Android USB Host devices — hardware-verified across **two SoC families**:
- **Samsung Galaxy S23 Ultra (`SM-S918B`)** — Qualcomm Snapdragon 8 Gen 2 (bypasses Qualcomm AudioReach/PAL/AGM/GSL ADSP 44.1 kHz UAC2 offload stall).
- **Samsung Galaxy Tab S10+** — MediaTek Dimensity 9300+.

---

## Milestone Status

- **Milestone 0 (Hardware-Verified):** Non-destructive UAC2 descriptor probe, `libusb_wrap_sys_device()` FD handoff, Clock Source `GET_CUR`/`GET_RANGE`/`CS_CLOCK_VALID_CONTROL` verification, shared `libusb1.0.so` (LGPL-2.1 §6(b)), 16 KB ELF page alignment, Windows 8.3 short-path NDK link fix.
- **Milestone 1 (Hardware-Verified on S23 Ultra & Tab S10+):** Real-time pipelined async ISO IN capture engine (`12 URBs × 32 HS microframes`, `nice=-19`, lock-free SPSC ring buffer, `S32_LE` 24-in-32 MSB / `S24_3LE` / `S16_LE` decoders), zero-allocation JNI pull API, live stereo dBFS RMS/peak meter, 10-second stereo 16-bit PCM WAV recorder, playback verification, and `FileProvider` WAV sharing. Verified at `~44,099.1 Hz` crystal-locked throughput, `0` XRUNs, `0` packet errors over 60 s soaks, clean mid-recording hot-unplug/replug recovery, and `0` USB FD leaks.
- **Milestone 2 (Next):** See [docs/milestone-2-handover.md](docs/milestone-2-handover.md).

---

## Project Structure

- **`:uac2-driver`** — Standalone Android library (`com.tonex.uac2`) containing:
  - `src/main/cpp/third_party/libusb/` — Vendored `libusb` v1.0.30 (LGPL-2.1), built as a shared library (`libusb1.0.so`) with `eventfd`, `timerfd`, and `CLOCK_MONOTONIC` condvars enabled for `arm64-v8a` and `armeabi-v7a` (16 KB ELF page aligned, LGPL-2.1 §6(b) compliant).
  - `src/main/cpp/uac2_descriptors.{h,cpp}` — Pure C++17 UAC2 descriptor parser, capture-path resolver, and ASCII-safe JSON serializer.
  - `src/main/cpp/spsc_ring_buffer.h`, `pcm_decoder.{h,cpp}`, `wav_writer.{h,cpp}` — Pure C++17 lock-free frame-aligned SPSC float32 ring buffer, PCM Type I decoders (`S32_LE` 24-in-32 MSB, `S24_3LE`, `S16_LE`), and RIFF/WAVE header/file writer (100% host-tested via `ctest`).
  - `src/main/cpp/usb_context.{h,cpp}` — RAII `libusb_init_context(LIBUSB_OPTION_NO_DEVICE_DISCOVERY)` + `libusb_wrap_sys_device()` wrapper (preserves Android FD ownership).
  - `src/main/cpp/uac2_probe.{h,cpp}` — Non-destructive UAC2 descriptor probe, per-interface kernel driver inspection, and optional Clock Source query.
  - `src/main/cpp/uac2_capture.{h,cpp}` & `jni_bridge.cpp` — Real-time pipelined async ISO IN capture engine (`12×32` URB pool, `nice=-19` USB event thread, zero-allocation RT callback, safe cancel/drain teardown) and `std::shared_ptr`-guarded JNI pull/telemetry bridge.
  - `src/main/kotlin/com/tonex/uac2/` — `Uac2UsbManager`, `NativeUac2Bridge`, `Uac2CaptureSession`, `Uac2CaptureModels`, `Uac2ProbeReport`, `WavFileWriter`, and `AudioLevelMeter`.
- **`:sample-app`** — Material 3 verification APK (`com.tonex.uac2.sample`) for USB enumeration, permission grant, live UAC2 ISO IN capture with stereo L/R dBFS meters & telemetry, 10-second WAV recording / playback / sharing, and Milestone 0 JSON probe export.

---

## Building & Testing

### 1. Host C++17 Unit Tests (Linux/macOS/Windows with CMake)
Runs descriptor golden tests (exact 327-byte TONEX Plug descriptor verified on S23 Ultra & Tab S10+), Clock Selector / `S24_3LE` / malformed descriptor tests, lock-free SPSC concurrency stress tests, PCM decoders, WAV writer, and end-to-end HS ISO microframe-to-WAV regression tests:

```bash
cmake -S uac2-driver/src/main/cpp -B build-host-tests -DUAC2_BUILD_TESTS=ON
cmake --build build-host-tests
ctest --test-dir build-host-tests --output-on-failure
```

### 2. Android Unit Tests, Library & Sample APK
Requires Android SDK (API 35), NDK `27.3.13750724`, and CMake `3.31.6`:

```bash
./gradlew :uac2-driver:testDebugUnitTest :uac2-driver:assembleDebug :sample-app:assembleDebug
```

APK output:
`sample-app/build/outputs/apk/debug/sample-app-debug.apk`

---

## Deploying to Android Hardware via ADB over Wi-Fi

Because the TONEX Plug occupies the device's USB-C port, deploy and inspect logs over Wi-Fi ADB:

```bash
# 1. With USB cable connected to PC (or pair directly via Android Wireless Debugging):
adb tcpip 5555
adb shell ip route

# 2. Unplug PC USB cable, connect over Wi-Fi:
adb connect <device-ip>:5555

# 3. Install and launch the sample APK:
./gradlew :sample-app:installDebug
adb shell am start -n com.tonex.uac2.sample/.MainActivity

# 4. Watch native + Kotlin logs while plugging in TONEX Plug:
adb logcat -s Uac2Native Uac2UsbManager Uac2CaptureSession ToneXUac2Sample
```

In the app:
1. Plug in the **TONEX Plug (`1963:00d5`)** via USB-C and grant the Android USB permission dialog when prompted.
2. Tap **Start Capture** to start real-time ISO IN streaming (`44100 Hz • 2ch • S32_LE • EP 0x84 • 12×32 URBs`) and verify live stereo L/R dBFS meters, `~44,100 frames/s` throughput, and `0` XRUNs.
3. Tap **Record 10s WAV** (or stop early), then **Play Last WAV** or **Share WAV** to verify clean 44.1 kHz stereo audio.
4. Optionally stop capture and tap **Probe Device** / **Copy JSON** / **Share JSON** for full UAC2 descriptor diagnostics.

---

## License Notes

- Project code: clean-room implementation.
- Vendored `libusb` v1.0.30 (`uac2-driver/src/main/cpp/third_party/libusb/`): GNU Lesser General Public License v2.1 (`COPYING`).
