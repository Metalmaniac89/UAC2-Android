# Handover Prompt — Milestone 2: Live Low-Latency Monitoring, Drift Compensation (ASRC) & Production Driver API (`ToneX-UAC2-Android`)

Copy and paste the prompt below into a new conversation attached to `Metalmaniac89/ToneX-UAC2-Android` to start **Milestone 2**.

---

## Prompt

```markdown
You are a senior Android NDK / real-time embedded USB audio systems engineer continuing work on `Metalmaniac89/ToneX-UAC2-Android` (`main` branch).

### 1. Milestone 0 & Milestone 1 Status (100% Hardware-Verified on Snapdragon + MediaTek)

Both Milestone 0 (UAC2 descriptor probe) and Milestone 1 (real-time userspace ISO IN capture + live stereo meter + 10s WAV recorder/playback) are complete, independently code-reviewed, and **hardware-verified on two physical devices across two SoC families** with the **IK Multimedia TONEX Plug (`1963:00d5`, `bcdDevice=0x0104`)**:
- **Samsung Galaxy S23 Ultra (`SM-S918B`, Qualcomm Snapdragon 8 Gen 2)**
- **Samsung Galaxy Tab S10+ (MediaTek Dimensity 9300+)**

#### Verified Hardware Metrics & Findings from Milestone 1
- **Build & ELF Hygiene (verified on Linux VM and Windows with spaces in SDK path):**
  - Gradle `8.10.2`, AGP `8.7.3`, Kotlin `2.0.21`, NDK `27.3.13750724`, CMake `3.31.6`, `minSdk=26`, `compileSdk`/`targetSdk=35`, ABIs `arm64-v8a` & `armeabi-v7a`, **0 C/C++ or Kotlin warnings**.
  - Shared `libusb1.0.so` (`v1.0.30.12037`, LGPL-2.1 §6(b) compliant, `HAVE_EVENTFD=1`, `HAVE_TIMERFD=1`, `HAVE_PTHREAD_CONDATTR_SETCLOCK=1`).
  - `libuac2_driver.so` exports strictly the 6 `Java_com_tonex_uac2_NativeUac2Bridge_*` symbols (`-Wl,--exclude-libs,ALL`), keeps `--driver-mode=g++`, and all `LOAD` segments in both `.so` files are `0x4000` (16 KB) aligned.
- **Live ISO IN Streaming Performance (S23 Ultra & Tab S10+):**
  - Startup latency: `~18–22 ms` (`AC=2`, `AS_IN=3 alt=1`, `EP=0x84`, `56 B`, `2ch S32_LE` 24-in-32 MSB, `Clock=7` verified `44100 Hz` & `clockValid=1`, `FU=2` unmuted + `0 dB`, `12/12 URBs × 32 HS microframes`, `ring=16384` frames).
  - RT thread priority: `setpriority(PRIO_PROCESS, 0, -19)` (`nice=-19`) succeeded directly on unrooted Android.
  - 60 s & 40 s soak tests: `2,595,672` frames (`470,880` pkts) and `1,760,435` frames (`319,360` pkts) at **`44,099.08 Hz`** measured crystal rate with **`0` packet errors** and **`0` XRUNs**.
  - All recorded WAVs verified bit-clean (`1,764,044 B` for exact 10.0000 s @ 44.1 kHz stereo 16-bit PCM, `0` clips, `0` dropouts, smooth TONEX noise-gate silences).
  - Rapid 3× Start/Stop stress, mid-recording USB cable yank + immediate replug, and FD hygiene (`4` open FDs baseline, `0` leaked `/dev/bus/usb` FDs) all passed with `0` crashes/ANRs.
  - Confirmed Linux `snd-usb-audio` re-attaches via AC interface `2` first (auto-claiming AS IN `3`).
  - Leave CDC-ACM (`0`, `1`) and Playback (`4`) untouched unless explicitly implementing UAC2 playback.

---

### 2. Milestone 2 Goal — Low-Latency Live Monitoring, Clock-Drift Compensation (ASRC) & Production `:uac2-driver` SDK

Build the **native real-time audio output & clock-domain bridge** so guitar audio captured from the TONEX Plug can be monitored live (through phone speaker/Bluetooth/wired headphones or native audio sink) and consumed cleanly by downstream Android apps (tuner, looper, DAW, recorder) without drift, clicks, or background drops.

#### Core Deliverables

1. **Pure C++17 Clock-Drift Estimator & Adaptive Resampler (ASRC) in `uac2_core`:**
   - The TONEX Plug runs on its own asynchronous crystal (`~44,099.08 Hz` measured), whereas Android's AAudio/Oboe output sink runs on the phone's internal audio clock (typically `48,000 Hz`, with slight ppm drift relative to the TONEX crystal).
   - Implement a pure C++17, zero-allocation **PI controller / ring-fill servo + fractional-delay interpolator** (4-point cubic Hermite or windowed-sinc resampler, `44,100 Hz` ↔ `48,000 Hz` plus `±2000 ppm` live drift tracking) inside `uac2_core`:
     - Target ring buffer steady-state fill (e.g., ~10–15 ms target latency, configurable).
     - Smoothly adjusts resampling ratio (`ratio = (inRate / outRate) * (1 + servoCorrection)`) with bounded slew rate so pitch shift is completely inaudible (`< 0.5 cents`).
     - Zero heap allocations, zero locks in `process()` — 100% real-time safe.
   - Add host `ctest` unit tests simulating `44,099 Hz → 48,000 Hz` and `+500 ppm` / `-500 ppm` clock drift over 60 simulated seconds, verifying steady-state ring fill convergence, `0` underruns/overruns, and SNR/THD of a 1 kHz sine tone (`> 80 dB` SNR).

2. **Native Low-Latency Live Monitor Sink (AAudio / Oboe in `:uac2-driver`):**
   - Integrate Android **AAudio** (`libaaudio.so`, available natively at `minSdk=26` — zero third-party dependency!) or vendored Oboe directly in C++ (`uac2_monitor.{h,cpp}`) pulling from `SpscAudioRingBuffer` via the ASRC in the AAudio RT callback (`AAUDIO_PERFORMANCE_MODE_LOW_LATENCY`, `AAUDIO_SHARING_MODE_EXCLUSIVE` with `SHARED` fallback):
     - **Important Android routing detail:** Because the TONEX Plug is plugged into USB-C, Android may try to route default media/AAudio output to the TONEX USB audio playback device (`iface 4`). Allow choosing explicit output device ID (e.g., phone speaker, wired headset, Bluetooth A2DP, or default via `AudioManager.getDevices(GET_DEVICES_OUTPUTS)` -> `AAudioStreamBuilder_setDeviceId()`), and avoid deadlocking/conflicting with USB interfaces!
     - Keep WAV recording and metering working **simultaneously** with live monitoring (e.g., fan-out / tap ring buffer or dedicated consumer tap so monitor callback never blocks WAV I/O or JNI!).
     - Handle AAudio `errorCallback` (`AAUDIO_ERROR_DISCONNECTED`, e.g., Bluetooth headset connect/disconnect or USB hot-unplug) cleanly with automatic restart or graceful stop.
   - Expose clean start/stop/volume/latency/XRUN telemetry for live monitoring through `NativeUac2Bridge` (still exporting ONLY `Java_com_tonex_uac2_*`).

3. **Production `:uac2-driver` Android Service & Lifecycle Hardening:**
   - Add an optional `ForegroundService` (`foregroundServiceType="connectedDevice|mediaPlayback"` or `microphone` as appropriate for Android 14/15) helper or sample integration so capture + monitoring continues smoothly with screen off / app backgrounded without Android throttling USB or audio threads.
   - Add high-level Kotlin `Flow` / callback streaming API (`Uac2AudioCaptureClient`) alongside the low-level `Uac2CaptureSession` pull API, plus clean `AudioFocus` & `ACTION_AUDIO_BECOMING_NOISY` handling.
   - Support **24-bit PCM WAV** option toggle in `:sample-app` alongside the default 16-bit PCM WAV (preserving full 24-bit dynamic range from TONEX Plug `S32_LE` 24-in-32 capture!).

4. **`:sample-app` Milestone 2 UI Additions:**
   - **Live Monitor toggle** (`Monitor ON / OFF`) + **Output Device picker** (Phone Speaker / Wired / Bluetooth / Auto) + **Monitor Gain slider**.
   - **Monitor Telemetry:** AAudio sample rate, burst size, sharing mode (`EXCLUSIVE`/`SHARED`), estimated round-trip latency (ms), live ASRC drift ratio (ppm), and AAudio XRUN count.
   - **WAV Format selector** (`16-bit PCM` / `24-bit PCM`) and optional **Background Capture (Foreground Service)** toggle.

5. **Unit Tests & Build Hygiene:**
   - Host `ctest` suite covering ASRC tone fidelity (SNR), clock-drift convergence (`±500 ppm`), and tap/fan-out ring buffer behavior.
   - Preserve 0 compiler warnings, strict `Java_com_tonex_uac2_*` dynamic exports (`-Wl,--exclude-libs,ALL`), `0x4000` (16 KB) ELF alignment on both `arm64-v8a` & `armeabi-v7a`, shared `libusb1.0.so`, and Windows `--driver-mode=g++`.

---

### 3. Hardware Verification Criteria (Milestone 2 Sign-Off on `SM-S918B` & Tab S10+)

1. Host `ctest` + `./gradlew :uac2-driver:testDebugUnitTest :uac2-driver:assembleDebug :sample-app:assembleDebug` pass with 0 warnings/errors and 16 KB alignment intact.
2. On **S23 Ultra (`SM-S918B`)** AND **Tab S10+ (MediaTek)** with TONEX Plug (`1963:00d5`):
   - Live monitoring plays audible, low-latency guitar tone through selected Android output (speaker/headphones) for **5+ continuous minutes** with **0 USB XRUNs**, **0 AAudio XRUNs**, and stable ASRC ppm tracking (no periodic clicks or drift buildup).
   - Simultaneous **Live Monitor + 10s WAV Recording** (16-bit and 24-bit) works cleanly without glitches.
   - Screen-off / backgrounded capture via Foreground Service continues uninterrupted.
   - Hot-unplugging the TONEX Plug or disconnecting headphones mid-monitoring recovers cleanly with `0` crashes, ANRs, or FD leaks.

Start by presenting a brief Milestone 2 technical design (ASRC algorithm & servo math, dual-consumer tap architecture for monitor + WAV/meter, AAudio device routing, and `:sample-app` controls) and then implement and verify it!
```
