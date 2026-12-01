# Handover Prompt — Milestone 3: Live Cross-Clock Monitoring (ASRC + AAudio), Foreground Service, Hardware Gain/Mute, Backing-Track Picker & Kotlin Flow SDK (`ToneX-UAC2-Android`)

Copy and paste the prompt below into a new conversation attached to `Metalmaniac89/ToneX-UAC2-Android` to start **Milestone 3**.

---

## Prompt

```markdown
You are a senior Android NDK / real-time embedded USB audio systems engineer continuing work on `Metalmaniac89/ToneX-UAC2-Android` (`main` branch).

### 1. Milestone 0, 1 & 2 Status (100% Hardware-Verified on Snapdragon + MediaTek)

Milestones 0 (UAC2 probe), 1 (ISO IN capture + meters + WAV recorder), and 2 (full-duplex ISO IN + ISO OUT + explicit 16.16 feedback + zero-unplug WAV playback) are complete, independently code-reviewed, and **hardware-verified on two physical devices across two SoC families** with the **IK Multimedia TONEX Plug (`1963:00d5`, `bcdDevice=0x0104`)**:
- **Samsung Galaxy S23 Ultra (`SM-S918B`, Qualcomm Snapdragon 8 Gen 2, DWC3)**
- **Samsung Galaxy Tab S10+ (MediaTek Dimensity 9300+, MTU3)**

#### Verified Hardware Metrics & Baseline
- **Build & ELF Hygiene (Linux VM + Windows with spaces in SDK path):**
  - Gradle `8.10.2`, AGP `8.7.3`, Kotlin `2.0.21`, NDK `27.3.13750724`, CMake `3.31.6`, `minSdk=26`, `compileSdk`/`targetSdk=35`, ABIs `arm64-v8a` & `armeabi-v7a`, **0 C/C++ or Kotlin warnings**.
  - Shared `libusb1.0.so` (`v1.0.30.12037`, LGPL-2.1 §6(b) compliant, `HAVE_EVENTFD=1`, `HAVE_TIMERFD=1`, `HAVE_PTHREAD_CONDATTR_SETCLOCK=1`).
  - `libuac2_driver.so` links `libusb1.0.so` (`DT_NEEDED`), keeps `--driver-mode=g++`, exports strictly `Java_com_tonex_uac2_*` (`-Wl,--exclude-libs,ALL`), and all `LOAD` segments in both `.so` files are `0x4000` (16 KB) aligned.
- **Verified TONEX Plug Full-Duplex Topology (byte-for-byte identical 327-byte probe JSON on S23 Ultra & Tab S10+):**
  - **CDC-ACM (untouched):** Interfaces `0` & `1`.
  - **Audio Control:** Interface `2` (`alt 0`), Clock Source `7` (`44100 Hz`, `clockValid=1`).
  - **Audio Streaming IN (Capture):** Interface `3` (`alt 1`), `EP 0x84` IN (Async, `56 B`, `bInterval=1`), `2 ch`, `subslot=4`, `24-bit` MSB `S32_LE`, `IT 1 -> FU 2 (chControls=[0x0f, 0x0f, 0x0f]) -> OT 3`.
  - **Audio Streaming OUT (Playback):** Interface `4` (`alt 1`), `EP 0x03` OUT (Async, `56 B`, `bInterval=1`) + **Explicit Feedback `EP 0x83` IN** (`bmAttributes=0x11`, `4 B`, `bInterval=4`), `2 ch`, `subslot=4`, `24-bit` MSB `S32_LE`, `IT 4 -> FU 5 (chControls=[0x0f, 0x0f, 0x0f]) -> OT 6`.
- **Verified Milestone 2 Full-Duplex Performance:**
  - Startup latency `28–35 ms`; single RT thread `uac2-iso-io` (`nice=-19`) running `28` concurrent URBs (`12 IN + 12 OUT + 4 FB`).
  - **S23 Ultra (`SM-S918B`):** `244.4 s` continuous full-duplex soak (`10,775,278` IN / `10,776,459` OUT frames, `244,336` feedback packets, `0` XRUNs), clean mid-recording USB cable yank (partial 24-bit WAV finalized cleanly), immediate replug (`70.6 s`, `0` XRUNs, `0` underruns), `0` USB FD leaks.
  - **Tab S10+ (MediaTek):** `148.5 s` continuous full-duplex soak (`6,546,951` IN vs `6,546,952` OUT frames — **1-frame crystal lock over 6.55M frames!** — `148,460` feedback packets, `0` packet errors, `0` XRUNs), clean `snd-usb-audio` re-attach (`AC iface 2` first), `0` USB FD leaks.

---

### 2. Milestone 3 Goal — Production Audio Platform & Kotlin Flow SDK

Turn `:uac2-driver` into a production-ready, embeddable Android USB audio SDK with **all five** capabilities below, using **pure Android NDK AAudio** (zero extra third-party dependencies, `minSdk=26` native) and a **Kotlin-first `Flow` SDK API** (while keeping the internal C++ `Uac2CaptureSession` / lock-free ring architecture cleanly decoupled so a future Milestone 4 `extern "C"` / Android Prefab C++ DSP API can be added with zero refactoring):

#### Core Deliverables

1. **Cross-Clock-Domain ASRC + Pure NDK AAudio Live Monitor (`uac2_core` + `uac2_driver`):**
   - **Pure C++17 Adaptive Sample Rate Converter (`asrc_resampler.{h,cpp}` in `uac2_core`, 100% host-testable via `ctest`):**
     - Bridges the TONEX Plug crystal clock (`~44,099.08 Hz`) to the Android device's local audio HAL clock (`48,000 Hz` or `44,100 Hz` — different oscillator!) with zero clicks, zero drift, and zero buffer overrun/underrun over multi-hour sessions.
     - Implement a clean, zero-allocation **cubic Hermite (or windowed-sinc / polyphase) fractional resampler** driven by a damped **PI/PID fill-level drift controller** targeting a steady midpoint occupancy in the monitor SPSC ring buffer (e.g. target fill `~50%` of a `2048`-frame ring, gently nudging ratio within `±1%` of `srcRate / dstRate` so pitch shift is completely inaudible `< 0.05%`!).
     - Add host `ctest` tests simulating `44,099.08 Hz -> 48,000.00 Hz` (and `44,099.08 Hz -> 44,103.50 Hz`) over 60 simulated seconds verifying zero underruns/overruns, steady ring fill convergence, and clean sine wave THD/SNR fidelity!
   - **Pure NDK AAudio Live Monitor (`aaudio_monitor.{h,cpp}` in `uac2_driver`, linking `-laaudio`):**
     - Native `AAudioStream` (`AAUDIO_DIRECTION_OUTPUT`, `AAUDIO_FORMAT_PCM_FLOAT`, stereo, `AAUDIO_PERFORMANCE_MODE_LOW_LATENCY`, `AAUDIO_SHARING_MODE_SHARED` with automatic fallback if exclusive/low-latency unavailable).
     - Explicit target output device routing via `AAudioStreamBuilder_setDeviceId(builder, androidDeviceId)` (queryable from Kotlin `AudioManager.getDevices(GET_DEVICES_OUTPUTS)` so the user can monitor live guitar through **Phone/Tablet Built-in Speaker**, **Bluetooth A2DP headphones**, or **Wired 3.5 mm / secondary headset** — never routing back to the detached TONEX Plug USB device!).
     - Dedicated lock-free `monitorRing_` fed directly in native C++ from `handleIsoCompletion` (zero JNI hops for live monitoring!) with configurable monitor gain & mute, graceful `AAudioStream_dataCallback` (zero locks, zero allocations, zero logging), and automatic recovery on `AAUDIO_ERROR_DISCONNECTED` (e.g., Bluetooth headset disconnect/reconnect).
     - Expose JNI controls: `nativeStartAudioMonitor(sessionHandle, outputDeviceId, gain)`, `nativeStopAudioMonitor(sessionHandle)`, `nativeSetAudioMonitorGain(sessionHandle, gain)` + telemetry (`monitorActive`, `monitorSampleRateHz`, `monitorUnderruns`, `monitorLatencyMs`).

2. **Hardware Gain & Mute Controls for Feature Units `FU 2` (Capture) & `FU 5` (Playback):**
   - Query `GET_RANGE` (`MIN`, `MAX`, `RES` in UAC2 1/256 dB signed `int16_t`) and `GET_CUR` for Mute (`0x01`) and Volume (`0x02`) on both Capture `FU 2` and Playback `FU 5` during startup or on demand.
   - Expose safe, thread-synchronized control transfer methods on `Uac2CaptureSession` / JNI:
     - `getHardwareMixerInfo()` (returns supported capture/playback dB range, current dB, mute state, and whether FU controls are writable).
     - `setCaptureMute(muted: Boolean)` / `setCaptureVolumeDb(db: Float)` (writes `FU 2`, clamping to device-reported `[minDb, maxDb]` and rounding to `resDb` step).
     - `setPlaybackMute(muted: Boolean)` / `setPlaybackVolumeDb(db: Float)` (writes `FU 5`, clamping to device-reported `[minDb, maxDb]`).
   - Important safety invariant: UAC2 control transfers (`libusb_control_transfer`) execute off the RT ISO thread (synchronized with `lifecycleMutex_` or a dedicated control guard while `wrapped_.handle()` is valid and never racing with `teardownUsbResourcesLocked()`!). Handle optional STALLs gracefully without failing streaming.
   - Add pure C++17 host `ctest` tests for UAC2 1/256 dB fixed-point conversion, `GET_RANGE` parsing, clamping, and step quantization.

3. **Foreground Service for Screen-Off / Background Streaming (`:uac2-driver` + `:sample-app`):**
   - Provide a reusable `Uac2AudioForegroundService` (or clean service helper + notification channel) compliant with Android 14/15 (`targetSdk = 35`):
     - Manifest permissions & service types: `FOREGROUND_SERVICE`, `FOREGROUND_SERVICE_MICROPHONE`, `FOREGROUND_SERVICE_MEDIA_PLAYBACK`, `FOREGROUND_SERVICE_CONNECTED_DEVICE` (with `POST_NOTIFICATIONS` runtime prompt on Android 13+).
     - Keeps full-duplex USB streaming, WAV recording, and backing-track playback alive with **0 XRUNs and 0 underruns when the screen turns off or app goes to background** on both Samsung One UI (S23 Ultra & Tab S10+).
     - Clean notification with live status ("TONEX Plug Full-Duplex Active — 44.1 kHz") and a **Stop** action button, plus automatic `stopSelf()` on USB detach or Stop.

4. **High-Level Kotlin Coroutines / `Flow` SDK API (`:uac2-driver`):**
   - Design an ergonomic, lifecycle-safe public Kotlin API (`TonexUac2Client` / `Uac2SessionController`) wrapping `Uac2UsbManager` + `Uac2CaptureSession`:
     - `val attachedDevices: StateFlow<List<Uac2DeviceInfo>>`
     - `val sessionState: StateFlow<Uac2SessionState>` (`Idle`, `PermissionPending`, `Starting`, `Streaming(streamInfo)`, `Error(reason)`)
     - `val telemetry: StateFlow<Uac2CaptureStats>`
     - `val audioLevels: StateFlow<StereoAudioLevels>`
     - `val capturedAudio: SharedFlow<AudioChunk>` (or zero-copy callback / reusable buffer listener for high-throughput consumers alongside `Flow` for UI!)
     - Clean suspend functions: `startFullDuplex(device, config)`, `stop()`, `startRecording(file, format)`, `stopRecording()`, `playWavToUsb(file, loop)`, `stopPlayback()`, `setMonitorOutput(deviceId, gain)`, `setCaptureVolumeDb(db)`, `setPlaybackVolumeDb(db)`.
   - Keep `Uac2CaptureSession` + `Uac2UsbManager` clean and backwards-compatible underneath, and keep C++ `Uac2CaptureSession` / `SpscAudioRingBuffer` decoupled from JNI so a future Milestone 4 `extern "C"` / Android Prefab C++ DSP API can be layered on with zero refactoring.

5. **Backing-Track File Picker & Updated `:sample-app` Verification UI:**
   - Add an Android SAF (`ActivityResultContracts.OpenDocument`) **Load Backing Track** picker supporting external `.wav` files (16-bit, 24-bit, 32-bit PCM/Float, with automatic sample-rate conversion via `asrc_resampler` or clean resampling if the imported backing track is `48 kHz` while TONEX Plug runs at `44.1 kHz`!) — and optionally decoding `.mp3` / `.m4a` / `.flac` via Android `MediaExtractor` + `MediaCodec` to float32 PCM so guitarists can jam along to ANY song on their phone directly through the TONEX Plug headphones while recording!
   - Update `:sample-app` UI with:
     - **Live Monitor Output** dropdown/selector (**Off**, **Phone Speaker**, **Bluetooth**, **Wired Headset**) + monitor gain slider (driven by ASRC + NDK AAudio).
     - **Hardware Mixer** card with live **Capture Gain / Mute (`FU 2`)** and **Playback Gain / Mute (`FU 5`)** sliders showing actual dB values from the TONEX Plug.
     - **Load Backing Track** button (SAF picker) + Play/Pause/Loop to TONEX Plug headphones while recording guitar simultaneously.
     - **Background Mode (Foreground Service)** enabled automatically while streaming so screen-off tests work seamlessly.

6. **Unit Tests & Build Hygiene:**
   - Host `ctest` for `asrc_resampler` (60s drift convergence `44099.08 -> 48000 Hz`, SNR/THD check, bounds/NaN safety) and UAC2 Feature Unit 1/256 dB math & `GET_RANGE` parsing.
   - Kotlin JUnit tests for `TonexUac2Client` state transitions, `Uac2HardwareMixer` dB clamping, and backing-track resampling/decoding helpers.
   - Maintain **0 C/C++ or Kotlin compiler warnings**, strict `Java_com_tonex_uac2_*` dynamic exports, `0x4000` (16 KB) ELF alignment on both `arm64-v8a` & `armeabi-v7a`, shared `libusb1.0.so`, and Windows `--driver-mode=g++`.

---

### 3. Hardware Verification Criteria (Milestone 3 Sign-Off on `SM-S918B` & Tab S10+)

1. Host `ctest` + `./gradlew :uac2-driver:testDebugUnitTest :uac2-driver:assembleDebug :sample-app:assembleDebug` pass with 0 warnings/errors and 16 KB ELF alignment + strict JNI symbol exports intact.
2. On **Galaxy S23 Ultra (`SM-S918B`)** AND **Galaxy Tab S10+ (MediaTek)** with TONEX Plug (`1963:00d5`):
   - **Live Cross-Clock Monitoring (60 s+):** Stream guitar from TONEX Plug (`~44,099 Hz`) live through ASRC + AAudio to **Phone Speaker** AND **Bluetooth headphones** with `0` capture XRUNs, `0` AAudio underruns, no audible clicks, and no drift.
   - **Hardware Gain/Mute (`FU 2` & `FU 5`):** Adjusting sliders visibly changes input meter level / TONEX headphone playback volume smoothly, and Mute toggles cleanly without disturbing streaming.
   - **Backing-Track Jam + Record:** Pick an external `.wav` (including a `48 kHz` file) or `.mp3` backing track via SAF → play through TONEX Plug headphones while simultaneously recording 24-bit guitar WAV with `0` XRUNs and `0` underruns.
   - **Screen-Off Foreground Service Soak (60 s+):** Lock screen during active full-duplex streaming + recording → unlock after 60 s+ → verify uninterrupted recording with `0` XRUNs and clean stop from notification action.
   - **Hot-Unplug Recovery:** Yank USB-C cable while AAudio monitor + Foreground Service + backing track are all active → `0` crashes/ANRs, Foreground Service stops cleanly, `0` leaked `/dev/bus/usb` FDs, immediate replug works.

---

### Future Roadmap Note — Milestone 4 (Optional Expansion)
Because `uac2_core` and `Uac2CaptureSession` remain decoupled from JNI, a future Milestone 4 can cleanly add a thin `extern "C"` C ABI (`uac2_native_api.h`) + Android **Prefab** AAR publishing so native C++ DSP / JUCE / DAW engines can consume the lock-free audio rings directly with zero JNI copies.

Start by presenting a brief Milestone 3 technical design (`asrc_resampler`, `aaudio_monitor`, Feature Unit `FU 2`/`FU 5` mixer controls, `Uac2AudioForegroundService`, `TonexUac2Client` Kotlin `Flow` SDK, and SAF backing-track pipeline) and then implement and verify it!
```
