# Handover Prompt — Milestone 2: Full-Duplex UAC2 Capture + Playback (`EP 0x03` OUT + `EP 0x83` Feedback) (`ToneX-UAC2-Android`)

Copy and paste the prompt below into a new conversation attached to `Metalmaniac89/ToneX-UAC2-Android` to start **Milestone 2**.

---

## Prompt

```markdown
You are a senior Android NDK / real-time embedded USB audio systems engineer continuing work on `Metalmaniac89/ToneX-UAC2-Android` (`main` branch).

### 1. Milestone 0 & Milestone 1 Status (100% Hardware-Verified on Snapdragon + MediaTek)

Both Milestone 0 (UAC2 descriptor probe) and Milestone 1 (real-time userspace ISO IN capture + live stereo meter + 10s WAV recorder/playback) are complete, independently code-reviewed, and **hardware-verified on two physical devices across two SoC families** with the **IK Multimedia TONEX Plug (`1963:00d5`, `bcdDevice=0x0104`)**:
- **Samsung Galaxy S23 Ultra (`SM-S918B`, Qualcomm Snapdragon 8 Gen 2)**
- **Samsung Galaxy Tab S10+ (MediaTek Dimensity 9300+)**

#### Verified Hardware Metrics & Wire Topology (327-byte Golden Descriptor)
- **Build & ELF Hygiene (verified on Linux VM and Windows with spaces in SDK path):**
  - Gradle `8.10.2`, AGP `8.7.3`, Kotlin `2.0.21`, NDK `27.3.13750724`, CMake `3.31.6`, `minSdk=26`, `compileSdk`/`targetSdk=35`, ABIs `arm64-v8a` & `armeabi-v7a`, **0 C/C++ or Kotlin warnings**.
  - Shared `libusb1.0.so` (`v1.0.30.12037`, LGPL-2.1 §6(b) compliant, `HAVE_EVENTFD=1`, `HAVE_TIMERFD=1`, `HAVE_PTHREAD_CONDATTR_SETCLOCK=1`).
  - `libuac2_driver.so` exports strictly `Java_com_tonex_uac2_*` (`-Wl,--exclude-libs,ALL`), keeps `--driver-mode=g++`, and all `LOAD` segments in both `.so` files are `0x4000` (16 KB) aligned.
- **Verified TONEX Plug Full-Duplex Topology (all sharing Clock Source `7` @ `44,100 Hz`):**
  - **CDC-ACM (leave untouched):** Interfaces `0` & `1`.
  - **Audio Control:** Interface `2` (`alt 0`), Clock Source `7` (`bmAttributes=0x03`, `bmControls=0x07`, `44100 Hz` verified, `clockValid=1`).
  - **Audio Streaming IN (Capture — verified in M1):**
    - Interface `3`, `alt 0` (0 EPs) / `alt 1` (1 EP): PCM Type I, **2 ch**, **`bSubslotSize = 4`**, **`bBitResolution = 24`** (MSB-aligned `S32_LE`), **EP `0x84` IN** (Isochronous Asynchronous, `bmAttributes=0x05`), **`wMaxPacketSize = 56`**, **`bInterval = 1`** (125 µs HS microframe).
    - Topology: `IT 1 (0x0201 Mic)` → `FU 2 (chControls=[0x0f, 0x0f, 0x0f])` → `OT 3 (0x0101 USB Streaming)`.
  - **Audio Streaming OUT (Playback — target for Milestone 2):**
    - Interface `4`, `alt 0` (0 EPs) / `alt 1` (2 EPs): PCM Type I, **2 ch**, **`bSubslotSize = 4`**, **`bBitResolution = 24`** (MSB-aligned `S32_LE`), **EP `0x03` OUT** (Isochronous Asynchronous, `bmAttributes=0x05`), **`wMaxPacketSize = 56`**, **`bInterval = 1`** (125 µs HS microframe).
    - **Explicit Feedback Endpoint:** **EP `0x83` IN** (Isochronous Feedback, `bmAttributes=0x11`, **`wMaxPacketSize = 4`**, **`bInterval = 4`** → every 8 microframes / 1 ms, UAC2 HS 16.16 fixed-point frames-per-microframe feedback value).
    - Topology: `IT 4 (0x0101 USB Streaming)` → `FU 5 (chControls=[0x0f, 0x0f, 0x0f])` → `OT 6 (0x0301 Speaker/Headphones)`.
- **Verified Milestone 1 Hardware Performance:**
  - Startup latency `~18–22 ms`; RT event thread `nice=-19` succeeded on unrooted Android.
  - 60 s & 40 s soaks: **`44,099.08 Hz`** measured crystal rate, **`0` packet errors**, **`0` XRUNs**, `0` leaked `/dev/bus/usb` FDs.
  - Confirmed Linux `snd-usb-audio` re-attaches via AC interface `2` first (auto-claiming sibling AS interfaces `3` & `4`).

---

### 2. Milestone 2 Goal — Full-Duplex Userspace UAC2 Capture + Playback (Zero Unplugging!)

Extend the userspace UAC2 driver so the **TONEX Plug functions simultaneously as BOTH capture AND playback device** (recording guitar on `EP 0x84` while playing back WAVs, test tones, or backing tracks directly to the TONEX Plug's headphone output on `EP 0x03` — with **no USB cable unplugging ever required**), plus explicit output-device routing when playing back to the phone/tablet speaker.

#### Core Deliverables

1. **Extend Descriptor Parser (`uac2_descriptors.{h,cpp}` in `uac2_core`):**
   - Add `Uac2PlaybackPath` resolution alongside `Uac2CapturePath` in `Uac2ParsedConfig`:
     - Resolve AS OUT interface (`4`, `alt 1`), data endpoint (`EP 0x03` OUT, Async, `wMaxPacketSize=56`, `bInterval=1`), optional explicit feedback endpoint (`EP 0x83` IN, `usageType == 0x01` Feedback, `wMaxPacketSize=4`, `bInterval=4`), PCM format (`2 ch`, `subslot=4`, `24-bit`), and AC topology (`IT 4` → `FU 5` → `OT 6`, Clock Source `7`).
   - Expose `playbackPaths` in probe JSON (`toJson`) and Kotlin `Uac2ProbeReport`.
   - Add host `ctest` assertions against the exact 327-byte S23 Ultra / Tab S10+ hardware fixture verifying `playbackPaths.size() == 1`, `EP 0x03`, feedback `EP 0x83`, `FU 5`, `Clock 7`.

2. **Pure C++17 PCM Encoder & UAC2 16.16 Feedback Pacer (`uac2_core`):**
   - Add `pcm_encoder.{h,cpp}` (inverse of `pcm_decoder`) encoding normalized `float32` stereo frames into MSB-aligned 24-in-32 `S32_LE` (plus `S24_3LE` and `S16_LE`) with zero allocations, NaN/Inf clamping, and exact scaling.
   - Add `uac2_feedback_pacer.{h,cpp}` implementing UAC2 High-Speed **16.16 fixed-point feedback parsing** and fractional-accumulator packet sizing:
     - Parses 4-byte LE feedback from `EP 0x83` (`samplesPerMicroframe = rawU32 / 65536.0`, e.g. `44100 / 8000 = 5.5125` → `0x00058333`), sanity-clamps within `±5%` of nominal rate (ignoring invalid/0 feedback), and falls back cleanly to nominal rate (`44100 / 8000`) or IN-locked pacing if feedback packets are absent.
     - Accumulates fractional frames per microframe to emit exact whole frames (`5` or `6`, clamped to `maxPacketBytes / frameBytes`) per HS microframe so `EP 0x03` never overflows or starves the TONEX Plug DAC!
   - Add thorough host `ctest` unit tests for `pcm_encoder` (round-trip with `pcm_decoder` across `S32_LE`/`S24_3LE`/`S16_LE`) and `uac2_feedback_pacer` (exact 16.16 decoding, fractional cadence averaging `44,100.00 Hz` and `44,099.08 Hz`, out-of-range feedback rejection, clamping to `wMaxPacketSize=56`).

3. **Full-Duplex Async ISO IN + ISO OUT + Feedback Engine (`uac2_capture.{h,cpp}` / `uac2_duplex`):**
   - Optional playback enable flag in `Uac2CaptureConfig` (`enablePlayback: Boolean = true`, default on for full-duplex when `playbackPaths` exists).
   - Startup additions (only claiming `acInterface=2`, `asInInterface=3`, and `asOutInterface=4`; still leaving CDC-ACM `0` & `1` untouched):
     - Detach & claim `asOutInterface` (`4`), set `alt 0`.
     - If `playbackPath.featureUnitId != 0` (`FU 5`): best-effort unmute & set `0 dB` volume (same pattern as `FU 2`).
     - Activate `SET_INTERFACE(asOutInterface, activeAltSetting)` (`alt 1`).
   - Single RT USB event thread (`uac2-iso-in/out`, `nice=-19`) running **three** lock-free async URB pools concurrently:
     - **ISO IN pool (`EP 0x84`):** existing 12 URBs × 32 microframes → decodes into capture `SpscAudioRingBuffer`.
     - **ISO OUT pool (`EP 0x03`):** 12 URBs × 32 microframes ← pulls from playback `SpscAudioRingBuffer` (`16384` frames), encodes via `pcm_encoder` using packet lengths computed by `uac2_feedback_pacer`, fills silence (`0x00`) cleanly on playback underrun (counting `playbackUnderruns` atomically — never stalls USB!).
     - **ISO Feedback IN pool (`EP 0x83`, when present):** 4 URBs × 4 packets (`4 B` each, `bInterval=4`) feeding atomic 16.16 rate updates to the OUT pacer.
   - **Zero-allocation RT callbacks** on all 3 pools; safe cancel/drain of all pools on stop or `LIBUSB_TRANSFER_NO_DEVICE` hot-unplug; restore `alt 0` on both `iface 3` & `iface 4`, release interfaces, re-attach `acInterface` (`2`) first (auto-reclaiming `3` & `4`).
   - Add zero-allocation JNI push API on `NativeUac2Bridge`:
     - `nativeWritePlaybackSamples(sessionHandle, floatBuffer, offsetFloats, numFrames): Int`
     - Extend `nativeGetCaptureStats` with playback telemetry (`playbackFramesWritten`, `playbackUnderruns`, `playbackRingAvailable`, `feedbackRateHz`, `playbackEnabled`).

4. **Zero-Unplug WAV Playback (TONEX Plug + Phone Speaker Routing) in `:sample-app`:**
   - **Play Last WAV → TONEX Plug (via Userspace ISO OUT):**
     - When capture/full-duplex session is active (TONEX Plug plugged in), **Play Last WAV** streams the recorded WAV file directly into `session.writePlaybackSamples(...)` so you hear your recorded guitar **through the TONEX Plug's headphones while still capturing** — zero unplugging!
     - Add a **Test Tone (440 Hz)** or **Loopback / Monitor Thru** button (optional toggle feeding capture frames back into playback ring with configurable gain) to verify full-duplex playback immediately even before recording a WAV!
   - **Play Last WAV → Phone/Tablet Speaker (without unplugging):**
     - When playing via Android `MediaPlayer` (e.g., session stopped, or user picks "Phone Speaker" output toggle), explicitly call `mediaPlayer.setPreferredDevice(builtInSpeaker)` via `AudioManager.getDevices(GET_DEVICES_OUTPUTS)` so Android never routes playback into the detached USB audio device!
   - **24-bit PCM WAV option** toggle alongside 16-bit PCM WAV (reusing existing `WavFormat.PCM_24` in `WavFileWriter.kt`).

5. **Unit Tests & Build Hygiene:**
   - Host `ctest` covering `Uac2PlaybackPath` + `EP 0x83` parsing on the 327-byte S23 Ultra / Tab S10+ fixture, `pcm_encoder` round-trip, and `uac2_feedback_pacer` 16.16 precision.
   - Keep 0 compiler warnings, strict `Java_com_tonex_uac2_*` dynamic exports, `0x4000` (16 KB) ELF alignment on both `arm64-v8a` & `armeabi-v7a`, shared `libusb1.0.so`, and Windows `--driver-mode=g++`.

---

### 3. Hardware Verification Criteria (Milestone 2 Sign-Off on `SM-S918B` & Tab S10+)

1. Host `ctest` + `./gradlew :uac2-driver:testDebugUnitTest :uac2-driver:assembleDebug :sample-app:assembleDebug` pass with 0 warnings/errors and 16 KB alignment intact.
2. On **S23 Ultra (`SM-S918B`)** AND **Tab S10+ (MediaTek)** with TONEX Plug (`1963:00d5`):
   - **Zero-unplug workflow:** Plug in TONEX Plug once → Start Full-Duplex → Record 10s WAV → tap **Play Last WAV** → hear clean recorded guitar through the **TONEX Plug's headphones** (and optionally switch to **Phone Speaker** without unplugging!).
   - **Simultaneous full-duplex soak (60 s+):** Stream 440 Hz tone or looping WAV OUT on `EP 0x03` while simultaneously recording guitar IN on `EP 0x84` with **`0` capture XRUNs**, **`0` playback underruns** (during active playback), steady feedback rate (`~44,099 Hz`), and clean audio in both directions (no clicks, no drift, no pitch shift).
   - Mid-duplex USB cable yank recovers with `0` crashes/ANRs/FD leaks and immediate replug succeeds.

---

### Roadmap Note — Milestone 3 (Next After Full-Duplex)
Once full-duplex TONEX Plug I/O is hardware-verified in Milestone 2, **Milestone 3** will add cross-clock-domain **ASRC + Android AAudio/Oboe output** (for live low-latency monitoring to phone speaker / Bluetooth / wired headsets while capturing), **Foreground Service** background capture, and a high-level Kotlin `Flow` SDK API for embedding `:uac2-driver` into downstream guitar/DAW apps.

Start by presenting a brief Milestone 2 technical design (`Uac2PlaybackPath`, `pcm_encoder`, `uac2_feedback_pacer`, tri-pool async URB architecture, JNI write API, and `:sample-app` zero-unplug playback controls) and then implement and verify it!
```
