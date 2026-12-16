# UAC2-Android

An unrooted, clean-room Android userspace **USB Audio Class 2.0 (UAC2)** full-duplex host audio driver and Kotlin/C++ SDK.

Built in **C++17 + vendored `libusb` v1.0.30** via Android NDK/CMake (`minSdk 26` / Android 8.0+, `targetSdk 35` / Android 15, `arm64-v8a` & `armeabi-v7a`, 16 KB ELF page aligned).

---

## Why UAC2-Android?

Android's built-in USB Audio stack (`AudioRecord`, `AudioTrack`, `AAudio`, and `Oboe`) routes through OEM/SoC USB Audio HALs that often struggle with class-compliant audio interfaces and guitar processors:
- **Qualcomm AudioReach / ADSP stalls** on 44.1 kHz UAC2 devices (common on Samsung Galaxy flagships).
- **Forced 48 kHz resampling** and inconsistent full-duplex capture + playback behavior across devices.
- **Missing or broken hardware mixer controls**, or silent failures when a device exposes composite interfaces (e.g., Audio + CDC-ACM).

**UAC2-Android** bypasses the Android USB Audio HAL completely—taking an open file descriptor from Android's standard `UsbManager` API (**no root required**) and driving the USB isochronous audio endpoints directly from a real-time native C++17 thread, then cleanly re-attaching the kernel `snd-usb-audio` driver when done.

---

## Key Capabilities

- **Generic UAC2 Full-Duplex Streaming (ISO IN + ISO OUT + Explicit Feedback):**
  - Dynamic USB configuration descriptor parsing—no hardcoded vendor/product IDs required.
  - Supports **16-bit (`S16_LE`)**, **24-bit packed (`S24_3LE`)**, and **24-in-32 MSB (`S32_LE`)** PCM Type I formats, with automatic UAC2 Clock Source sample-rate negotiation (`GET_RANGE` / `SET_CUR` / `GET_CUR` / clock validity).
  - Crystal-locked playback pacing via UAC2 16.16/10.14 explicit feedback endpoints (with automatic capture-locked fallback when no feedback endpoint is exposed).
  - Tunable USB URB buffering (`numUrbs`, `playbackNumUrbs`, `packetsPerUrb`, capture/playback ring sizes) to trade off ultra-low latency vs. background stability.
- **Zero-JNI Cross-Clock Live Monitoring (ASRC + AAudio):**
  - Pure C++17 8-tap Blackman-windowed sinc **Adaptive Sample Rate Converter (ASRC)** with a critically-damped PI fill controller bridges asynchronous USB clocks (e.g., 44.1 kHz) to Android speakers, wired headphones, or Bluetooth (e.g., 48 kHz) without drift or clicks.
  - Drives Android NDK **AAudio** (`LOW_LATENCY`, `AAUDIO_USAGE_GAME` on API 28+) directly from the native ring buffer with automatic `AAUDIO_ERROR_DISCONNECTED` recovery that refuses accidental fallback back to the USB interface.
- **Hardware Mixer (`Feature Unit`) + Native SW DSP Fallback:**
  - Probes UAC2 Feature Unit gain/mute ranges and verifies writes with `SET_CUR` → `GET_CUR` read-back.
  - Automatically engages click-free, smoothed native C++ SW DSP gain & mute when device firmware stubs hardware Feature Unit controls.
- **Modern Kotlin Coroutines / `Flow` SDK (`TonexUac2Client`):**
  - Lifecycle-safe `StateFlow` / `SharedFlow` streams for device discovery, session state, lock-free telemetry, stereo RMS/peak dBFS meters, and captured PCM audio.
  - Zero-copy real-time DSP callback (`AudioChunkListener`) running on a `THREAD_PRIORITY_AUDIO` thread.
  - Built-in **16-bit / 24-bit WAV recording** and **backing-track playback** (`.wav`, `.mp3`, `.m4a`, `.flac` with automatic streaming resampling and optional recording mix).
  - Configurable playback feeder profiles (`PlaybackTuning.FILE_DEFAULT` for backing tracks and `PlaybackTuning.LIVE_STREAM` for low-latency streams).
- **Screen-Off & Background Resilient:**
  - Includes an Android 14/15 (`targetSdk 35`) compliant `Uac2AudioForegroundService` with partial WakeLock and notification Stop control.
  - Detaches only the Audio Control & Audio Streaming USB interfaces (leaving sibling USB interfaces untouched) and survives mid-stream hot-unplug/replug with zero FD leaks.

---

## Architecture Overview

```text
USB Audio Interface (UAC2)
   │  ISO IN (capture) / ISO OUT (playback) / ISO Feedback IN
   ▼
Android UsbManager FD ──► libusb_wrap_sys_device() (userspace, no root)
   │
   ▼
Native C++17 RT USB Event Thread (nice=-19, zero locks / zero allocs)
   ├──► Lock-free SPSC Monitor Ring ──► C++ ASRC ──► NDK AAudio (Speaker / Wired / BT)
   ├──► Lock-free SPSC Capture Ring ──► JNI ──► TonexUac2Client (Kotlin SDK / Flows / DSP / WAV)
   └──◄ Lock-free SPSC Playback Ring ◄── JNI ◄── Backing Track / Live PCM / Monitor Thru
```

---

## Verified Hardware

**USB Audio Class 2.0 (UAC2) Interfaces:**
- **IK Multimedia TONEX Plug (`1963:00d5`, `bcdDevice=0x0104`)** — Full-duplex capture, playback, explicit feedback, AAudio/BT monitoring, SW DSP mixer, WAV recording, and hot-unplug verified across multi-minute soak tests.
- **HeadRush Flex Prime** — Auto-detected and verified working via generic UAC2 descriptor discovery and streaming.

**Android USB Host Devices (two SoC families):**
- **Samsung Galaxy S23 Ultra (`SM-S918B`)** — Qualcomm Snapdragon 8 Gen 2 (bypasses Qualcomm AudioReach/PAL/AGM/GSL ADSP 44.1 kHz UAC2 offload stall).
- **Samsung Galaxy Tab S10+** — MediaTek Dimensity 9300+.

*Tested another UAC2 audio interface or guitar processor? Install `:sample-app`, run **Probe → Share Report**, and open an issue with your probe JSON to expand this list.*

---

## Quick Start (Kotlin SDK)

```kotlin
val client = TonexUac2Client(applicationContext)

// 1. Pick an attached USB Audio / UAC2 device
val device = client.refreshDevices().firstOrNull() ?: return

// 2. Receive zero-copy interleaved float32 audio chunks for real-time DSP
client.addAudioChunkListener { samples, frameCount, channels, sampleRateHz ->
    // Process audio frames on the audio consumer thread (do not retain `samples`)
}

// 3. Request Android USB permission & start full-duplex streaming
val result = client.startFullDuplex(
    device = device,
    config = Uac2CaptureConfig(
        requestedSampleRateHz = 44100,
        enablePlayback = true,
    ),
    enableForegroundService = true,
)

// 4. Optional: monitor USB input on phone speaker / wired headset / Bluetooth via ASRC + AAudio
val speaker = AudioOutputDeviceHelper.listMonitorOutputs(context)
    .firstOrNull { it.category == MonitorOutputDevice.Category.SPEAKER }
if (speaker != null) {
    client.setMonitorOutput(speaker.deviceId, gain = 1.0f)
}

// 5. Optional: record 24-bit WAV or stream a backing track to the USB interface's headphones
client.startRecording(File(filesDir, "take.wav"), WavFormat.PCM_24)
client.playBackingTrack(File(filesDir, "backing.mp3"), loop = true)

// 6. Clean teardown (re-attaches kernel snd-usb-audio and closes UsbDeviceConnection)
client.stop()
client.close()
```

### Included Sample App (`:sample-app`)

The repository includes a Material 3 Android sample app (`com.tonex.uac2.sample`) demonstrating the full SDK:
- Non-destructive UAC2 descriptor probe with JSON clipboard copy & share.
- Full-duplex streaming with live stereo dBFS RMS/peak meters and real-time URB/feedback telemetry.
- Cross-clock ASRC + AAudio live monitor output switcher (Speaker / Wired / Bluetooth) and gain slider.
- Capture & playback hardware/SW DSP mixer sliders and mute switches.
- SAF backing-track picker (`.wav`, `.mp3`, `.m4a`, `.flac`), 16/24-bit WAV recorder, optional mixed WAV recording, and WAV playback/sharing.

---

## Building, Testing & Development

See **[development.md](development.md)** for:
- Detailed repository and C++/Kotlin module structure
- Running the host C++17 unit test suite (`cmake` / `ctest`) and Android Gradle builds
- Deploying and debugging on Android hardware over Wi-Fi ADB
- Milestone development history and hardware soak-test verification results

---

## License & Third-Party Notices

- **Original project code:** Licensed under the **Apache License, Version 2.0** — see [LICENSE](LICENSE) and [NOTICE](NOTICE).
- **Vendored `libusb` v1.0.30** (`uac2-driver/src/main/cpp/third_party/libusb/`): Licensed under the **GNU Lesser General Public License, Version 2.1 (LGPL-2.1)** — see [COPYING](uac2-driver/src/main/cpp/third_party/libusb/COPYING). `libusb` is built and packaged as a separate shared library (`libusb1.0.so`) dynamically linked by the native driver in accordance with LGPL-2.1 §6(b). Applications distributing this library must retain the `libusb` LGPL-2.1 copyright notice and comply with LGPL-2.1 obligations for `libusb1.0.so`.

## Trademarks & Non-Affiliation

This project is an independent, clean-room open-source USB Audio Class 2.0 (UAC2) host driver. It is **not affiliated with, endorsed by, or sponsored by** IK Multimedia Production srl, inMusic Brands (HeadRush), Samsung Electronics, Qualcomm, MediaTek, or Google. All product names, logos, and trademarks (including TONEX, TONEX Plug, HeadRush, Flex Prime, Galaxy, Snapdragon, Dimensity, and Android) belong to their respective owners and are referenced solely for identification and hardware compatibility documentation.

*(Note: The Kotlin/JNI package namespace `com.tonex.uac2` is preserved for backward compatibility with existing downstream integrations.)*
