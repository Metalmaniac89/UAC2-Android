# UAC2-Android

Clean-room, unrooted Android userspace **USB Audio Class 2.0 (UAC2)** full-duplex Host audio driver & Kotlin/C++ SDK, built in **C++17 + vendored `libusb` v1.0.30** via Android NDK/CMake.

Designed for real-time instrument, recording, and full-duplex audio workflows on Android USB Host devices—bypassing OEM/SoC USB Audio HAL issues (such as Qualcomm AudioReach/ADSP 44.1 kHz stalls and forced 48 kHz resampling) with generic UAC2 descriptor discovery.

### Verified Hardware

**USB Audio Class 2.0 (UAC2) Interfaces:**
- **IK Multimedia TONEX Plug (`1963:00d5`, `bcdDevice=0x0104`)** — Primary development target, full-duplex hardware-verified across both SoC families below.
- **HeadRush Flex Prime** — Auto-detected and verified working via generic UAC2 descriptor discovery and streaming.

**Android USB Host Devices (two SoC families):**
- **Samsung Galaxy S23 Ultra (`SM-S918B`)** — Qualcomm Snapdragon 8 Gen 2 (bypasses Qualcomm AudioReach/PAL/AGM/GSL ADSP 44.1 kHz UAC2 offload stall).
- **Samsung Galaxy Tab S10+** — MediaTek Dimensity 9300+.

---

## Milestone Status

- **Milestone 0 (Hardware-Verified):** Non-destructive UAC2 descriptor probe, `libusb_wrap_sys_device()` FD handoff, Clock Source `GET_CUR`/`GET_RANGE`/`CS_CLOCK_VALID_CONTROL` verification, shared `libusb1.0.so` (LGPL-2.1 §6(b)), 16 KB ELF page alignment, Windows 8.3 short-path NDK link fix.
- **Milestone 1 (Hardware-Verified on S23 Ultra & Tab S10+):** Real-time pipelined async ISO IN capture engine (`12 URBs × 32 HS microframes`, `nice=-19`, lock-free SPSC ring buffer, `S32_LE` 24-in-32 MSB / `S24_3LE` / `S16_LE` decoders), zero-allocation JNI pull API, live stereo dBFS RMS/peak meter, 10-second stereo 16-bit PCM WAV recorder, playback verification, and `FileProvider` WAV sharing.
- **Milestone 2 (Hardware-Verified on S23 Ultra & Tab S10+):** Full-duplex userspace UAC2 capture + playback (`EP 0x84` IN + `EP 0x03` OUT + `EP 0x83` explicit 16.16 feedback IN) on a single `nice=-19` RT thread (`28` concurrent URBs), real-time PCM encoder, exact rational/32.32 feedback pacer, streaming 16/24/32-bit `WavFileReader`, zero-unplug WAV playback to TONEX Plug headphones OR phone/tablet built-in speaker (`setPreferredDevice`), 440 Hz test tone, Monitor Thru loopback, and 24-bit PCM WAV recording.
  - **S23 Ultra (`SM-S918B`) verified:** `28 ms` startup, `nice=-19`, `244.4 s` continuous full-duplex soak (`10,775,278` IN / `10,776,459` OUT frames, `244,336` feedback packets, `0` XRUNs), mid-stream cable yank + instant replug (`70.6 s`, `0` XRUNs, `0` underruns), `0` USB FD leaks.
  - **Tab S10+ (MediaTek) verified:** `35 ms` startup, `nice=-19`, `148.5 s` continuous full-duplex soak (`6,546,951` IN vs `6,546,952` OUT frames — 1-frame crystal lock over 6.55M frames!, `148,460` feedback packets, `0` packet errors, `0` XRUNs), clean `snd-usb-audio` re-attach, `0` USB FD leaks.
- **Milestone 3 (Hardware-Verified on S23 Ultra & Tab S10+):**
  - **Cross-Clock ASRC + Pure NDK AAudio Live Monitor:** Pure C++17 zero-allocation 8-tap Blackman-windowed sinc `AsrcResampler` (`256`-phase LUT + critically-damped PI fill controller with burst-adaptive `targetFillFrames` inside a `4096`-frame ring, `0.00015%` steady-state drift, `> 80 dB` SINAD, `< -150 dB` THD) + `AaudioLiveMonitor` (`-laaudio`, `PCM_FLOAT` stereo, `LOW_LATENCY` with automatic fallback, `AAUDIO_USAGE_GAME` on API 28+ via `dlsym`, explicit `setDeviceId` routing excluding USB devices, automatic `AAUDIO_ERROR_DISCONNECTED` recovery refusing silent fallback to USB, zero JNI hops from `handleIsoCompletion`).
  - **Hardware Gain & Mute Controls (`FU 2` Capture & `FU 5` Playback) + Native `SW DSP` Fallback:** Pure C++17 `uac2_mixer` 1/256 dB signed fixed-point math & `GET_RANGE` parser + `SET_CUR`→`GET_CUR` hardware read-back verification. Automatically engages lock-free smoothed native C++ SW DSP gain & mute (`[-60..+6 dB]` Capture / `[-60..0 dB]` Playback) when firmware stubs Feature Unit writes (verified on TONEX Plug `1963:00d5`).
  - **Android 14/15 Foreground Service (`Uac2AudioForegroundService`):** Compliant with `targetSdk = 35` (`connectedDevice|mediaPlayback|microphone` with runtime `RECORD_AUDIO` gating & `SecurityException` fallback), partial WakeLock for screen-off Samsung One UI streaming, live status notification with **Stop** action, and automatic `stopSelf()`.
  - **Kotlin Coroutines / `Flow` SDK (`TonexUac2Client`):** Lifecycle-safe `StateFlow`/`SharedFlow` API (`attachedDevices`, `sessionState`, `telemetry`, `audioLevels`, `capturedAudio` + zero-copy `AudioChunkListener`, `hardwareMixer`, `recordingStatus`, `playbackStatus`) wrapping `Uac2UsbManager` + `Uac2CaptureSession` while keeping the C++ core decoupled for a future Milestone 4 `extern "C"` / Prefab DSP API.
  - **Backing-Track Picker, Resampling & Optional Recording Mix:** Android SAF (`OpenDocument`) loader supporting external `.wav` (16/24/32-bit PCM & 32-bit float) and compressed `.mp3`/`.m4a`/`.flac` via `MediaExtractor` + `MediaCodec`, with pure-Kotlin `PcmStreamingResampler` (8-tap Blackman-windowed sinc, e.g. `48 kHz -> 44.1 kHz`), plus optional **Mix Backing Track into WAV Recording** toggle (isolated guitar by default).
  - **S23 Ultra (`SM-S918B`, Snapdragon 8 Gen 2) verified:** `7m46s` continuous full-duplex soak (`20,560,949` IN / `20,562,394` OUT frames, `466,203` feedback packets, `0` XRUNs, `0` underruns), FGS (`types=0x12`) + screen-off partial WakeLock, `25.5 MB` 24-bit WAV recording, `MediaCodec` MP3 streaming, AAudio Speaker & Bluetooth monitor + BT disconnect refusal of USB fallback, hot-unplug/replug, `0` USB FD leaks.
  - **Tab S10+ (MediaTek Dimensity 9300+) verified:** `4m46s` continuous full-duplex soak (`12,618,181` IN / `12,618,039` OUT frames, `286,128` feedback packets, `0` XRUNs, `0` underruns), FGS (`types=0x12`) + screen-off partial WakeLock (`4m30s`), automatic `FU 2`/`FU 5` read-back detection → native `SW DSP` mixer verified on both Capture & Playback, AAudio Speaker & Bluetooth monitor (`burst=256, buf=512, targetFill=541, estLat=22.9 ms`, `0` underruns), 48 kHz WAV resampling + mixed WAV recording toggle, hot-unplug & clean replug.

---

## Project Structure

- **`:uac2-driver`** — Standalone Android library (`com.tonex.uac2`) containing:
  - `src/main/cpp/third_party/libusb/` — Vendored `libusb` v1.0.30 (LGPL-2.1), built as a shared library (`libusb1.0.so`) with `eventfd`, `timerfd`, and `CLOCK_MONOTONIC` condvars enabled for `arm64-v8a` and `armeabi-v7a` (16 KB ELF page aligned, LGPL-2.1 §6(b) compliant).
  - `src/main/cpp/uac2_descriptors.{h,cpp}` — Pure C++17 UAC2 descriptor parser, capture & playback path resolvers (`Uac2CapturePath`, `Uac2PlaybackPath` with explicit feedback EP), and ASCII-safe JSON serializer.
  - `src/main/cpp/spsc_ring_buffer.h`, `pcm_decoder.{h,cpp}`, `pcm_encoder.{h,cpp}`, `uac2_feedback_pacer.{h,cpp}`, `wav_writer.{h,cpp}`, `asrc_resampler.{h,cpp}`, `uac2_mixer.{h,cpp}` — Pure C++17 lock-free SPSC float32 ring buffer, symmetric PCM Type I codecs, UAC2 16.16/10.14 feedback pacer, RIFF/WAVE writer, adaptive cross-clock windowed-sinc ASRC, and UAC2 1/256 dB Feature Unit mixer math/parser (100% host-tested via `ctest`).
  - `src/main/cpp/usb_context.{h,cpp}`, `uac2_probe.{h,cpp}`, `aaudio_monitor.{h,cpp}`, `uac2_capture.{h,cpp}`, `jni_bridge.cpp` — RAII `libusb_wrap_sys_device()`, non-destructive probe, pure-NDK AAudio live monitor (`-laaudio`), real-time tri-pool full-duplex async engine (`12` ISO IN + `12` ISO OUT + `4` Feedback IN URBs on a single `nice=-19` thread), thread-safe FU mixer control transfers, and `std::shared_ptr`-guarded JNI bridge.
  - `src/main/kotlin/com/tonex/uac2/` — `TonexUac2Client`, `Uac2SessionStateMachine`, `Uac2AudioForegroundService`, `Uac2HardwareMixer`, `AudioOutputDeviceHelper`, `PcmStreamingResampler`, `BackingTrackAudioSource`, `Uac2UsbManager`, `NativeUac2Bridge`, `Uac2CaptureSession`, `Uac2CaptureModels`, `Uac2ProbeReport`, `WavFileWriter`, `WavFileReader`, and `AudioLevelMeter`.
- **`:sample-app`** — Material 3 verification APK (`com.tonex.uac2.sample`) powered by `TonexUac2Client` with USB probe, full-duplex streaming & stereo L/R dBFS meters, Live Cross-Clock Monitor (Speaker / Bluetooth / Wired Headset + Gain), Hardware Mixer (`FU 2` Capture / `FU 5` Playback), SAF Backing-Track Picker (`.wav`/`.mp3`/`.m4a`/`.flac` with auto-resampling), 16/24-bit WAV recording, automatic Foreground Service, and JSON/WAV sharing.

---

## Building & Testing

### 1. Host C++17 Unit Tests (Linux/macOS/Windows with CMake)
Runs descriptor golden tests (exact 327-byte TONEX Plug descriptor verified on S23 Ultra & Tab S10+ for both capture and playback/feedback paths), lock-free SPSC concurrency stress tests, PCM encoder/decoder round-trips, UAC2 16.16/10.14 feedback pacer precision tests, WAV writer, 60-second cross-clock ASRC drift convergence & spectral SINAD/THD tests, and UAC2 Feature Unit 1/256 dB mixer tests:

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
adb install -r sample-app/build/outputs/apk/debug/sample-app-debug.apk
adb shell am start -n com.tonex.uac2.sample/.MainActivity

# 4. Watch native + Kotlin logs while plugging in TONEX Plug:
adb logcat -v time Uac2Native:I ToneXUac2Sample:I Uac2UsbManager:I Uac2CaptureSession:I *:S
```

---

## License & Third-Party Notices

- **Original project code:** Licensed under the **Apache License, Version 2.0** — see [LICENSE](LICENSE) and [NOTICE](NOTICE).
- **Vendored `libusb` v1.0.30** (`uac2-driver/src/main/cpp/third_party/libusb/`): Licensed under the **GNU Lesser General Public License, Version 2.1 (LGPL-2.1)** — see [COPYING](uac2-driver/src/main/cpp/third_party/libusb/COPYING). `libusb` is built and packaged as a separate shared library (`libusb1.0.so`) dynamically linked by the native driver in accordance with LGPL-2.1 §6(b). Applications distributing this library must retain the `libusb` LGPL-2.1 copyright notice and comply with LGPL-2.1 obligations for `libusb1.0.so`.

## Trademarks & Non-Affiliation

This project is an independent, clean-room open-source USB Audio Class 2.0 (UAC2) host driver. It is **not affiliated with, endorsed by, or sponsored by** IK Multimedia Production srl, inMusic Brands (HeadRush), Samsung Electronics, Qualcomm, MediaTek, or Google. All product names, logos, and trademarks (including TONEX, TONEX Plug, HeadRush, Flex Prime, Galaxy, Snapdragon, Dimensity, and Android) belong to their respective owners and are referenced solely for identification and hardware compatibility documentation.

*(Note: The Kotlin/JNI package namespace `com.tonex.uac2` is preserved for backward compatibility with existing downstream integrations.)*
