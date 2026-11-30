# Handover Prompt — Milestone 1: Raw ISO IN Capture to WAV (`ToneX-UAC2-Android`)

Copy and paste the prompt below into a new conversation attached to `Metalmaniac89/ToneX-UAC2-Android` to start **Milestone 1**.

---

## Prompt

```markdown
You are a senior Android NDK / embedded USB audio systems engineer continuing work on `Metalmaniac89/ToneX-UAC2-Android` (`main` branch).

### 1. Milestone 0 Status (100% Hardware-Verified on Snapdragon + MediaTek)

Milestone 0 is complete, code-reviewed, and verified on **two physical devices across two SoC families** with the **IK Multimedia TONEX Plug (`1963:00d5`, `bcdDevice=0x0104`)**:
- **Samsung Galaxy S23 Ultra (`SM-S918B`, Qualcomm Snapdragon 8 Gen 2, ADB serial `R5CW509L7BP`)** — 76 ms detach/query/re-attach, 0 warnings, 0 crashes.
- **Samsung Galaxy Tab S10+ (MediaTek Dimensity 9300+)** — byte-for-byte identical 327-byte probe & clock query (`44100 Hz`, `clockValid=true`, 85 ms detach/query/re-attach), 0 warnings, 0 crashes.

- **Toolchain & Native Build (verified on both Linux VM and Windows with spaces in SDK path):**
  - Gradle `8.10.2`, AGP `8.7.3`, Kotlin `2.0.21`, NDK `27.3.13750724`, CMake `3.31.6`, `minSdk=26`, `compileSdk`/`targetSdk=35`, ABIs `arm64-v8a` & `armeabi-v7a`.
  - Vendored `libusb` `v1.0.30` built as a **shared library (`libusb1.0.so`)** for LGPL-2.1 §6(b) compliance, with `HAVE_EVENTFD=1`, `HAVE_TIMERFD=1`, and `HAVE_PTHREAD_CONDATTR_SETCLOCK=1` enabled in `uac2-driver/src/main/cpp/CMakeLists.txt`.
  - `libuac2_driver.so` links `uac2_core`, `usb1.0`, and `log` with `--driver-mode=g++` (Windows 8.3 short-path `CLANG_~1.EXE` fix), `-Wl,--exclude-libs,ALL` (only `Java_com_tonex_uac2_*` exported), and `-Wl,-z,max-page-size=16384` (16 KB ELF alignment verified on both `.so` files).
  - Pure C++17 `uac2_core` has a host `ctest` suite (`uac2-driver/src/main/cpp/tests/test_uac2_descriptors.cpp`) including the **exact 327-byte real hardware configuration descriptor** captured from the TONEX Plug on `SM-S918B`.

- **Live Hardware Probe Findings (`SM-S918B` + `1963:00d5`):**
  - `libusb_init_context(LIBUSB_OPTION_NO_DEVICE_DISCOVERY)` + `libusb_wrap_sys_device(ctx, fd, &handle)` works cleanly with 0 crashes and 0 FD leaks (`hpriv->fd_keep = 1`; Kotlin `UsbDeviceConnection.close()` owns FD lifetime).
  - `libusb` version loaded on S23 Ultra: `1.0.30.12037`; `descriptorSource: "libusb_control_transfer"`; `usbSpeed: "HIGH (480 Mbps)"`; `327 / 327` bytes parsed with `0` warnings.
  - All 5 interfaces (`0..4`) initially report `kernelDriverActive = 1`.
  - Without detaching, class control transfers to AC interface `2` return `LIBUSB_ERROR_IO` on Android `usbdevfs`.
  - **With `libusb_detach_kernel_driver(handle, 2)` + `libusb_claim_interface(handle, 2)`:**
    - `GET_CUR CS_SAM_FREQ_CONTROL` (Clock Source `7`, `wIndex=0x0702`) -> **`44100 Hz`**
    - `GET_CUR CS_CLOCK_VALID_CONTROL` -> **`true`**
    - `GET_RANGE CS_SAM_FREQ_CONTROL` -> **`[{ minHz: 44100, maxHz: 44100, resHz: 0 }]`**
    - `libusb_release_interface(handle, 2)` + `libusb_attach_kernel_driver(handle, 2)` succeeded cleanly (`status: "OK"`, 76 ms total).
  - Resolved capture topology (verified 1:1 against Windows USBPcap):
    - **Leave CDC-ACM Interfaces `0` & `1` and Playback Interface `4` untouched.**
    - **Audio Control:** Interface `2` (`alt 0`), Clock Source `7` (`bmAttributes=0x03`, `bmControls=0x07`), Input Terminal `1` (`0x0201` Mic, 2 ch) -> Feature Unit `2` (`chControls=[0x0f, 0x0f, 0x0f]` — Mute & Volume R/W on ch 0/1/2) -> Output Terminal `3` (`0x0101` USB Streaming).
    - **Audio Streaming IN:** Interface `3`, `alt 0` (0 EPs) / `alt 1` (1 EP): PCM Format Type I, **2 channels**, **`bSubslotSize = 4`**, **`bBitResolution = 24`**, **EP `0x84` IN**, Isochronous Asynchronous (`bmAttributes=0x05`), **`wMaxPacketSize = 56`**, **`bInterval = 1`** (125 µs HS microframe).
  - Hot-unplug mid-session tested cleanly with 0 crashes.

---

### 2. Milestone 1 Goal — Raw ISO IN Capture to WAV on S23 Ultra

Build the **real-time userspace UAC2 ISO IN capture engine** in `:uac2-driver` and wire a live level meter + 10-second WAV recorder + playback verification button into `:sample-app`.

#### Exact Capture Startup, Streaming & Teardown Protocol (Verified Wire Spec)
1. **Open & Configure:**
   - Kotlin opens `UsbDeviceConnection` (keeps it alive for the entire capture session; closes ONLY after native `stopCapture()` has finished joining threads and calling `libusb_close()`!).
   - Native wraps `fd` via `UsbContext` + `WrappedUsbDevice`.
   - Parse active config descriptor (reusing `uac2_descriptors`) and resolve target `Uac2CapturePath` (Interfaces `2` & `3`, alt `1`, EP `0x84`, Clock `7`, FU `2`).
   - Detach kernel driver (if `libusb_kernel_driver_active == 1`) and claim **only** `acInterface` (`2`) and `asInInterface` (`3`). Track which interfaces were detached for best-effort re-attach on teardown.
   - `libusb_set_interface_alt_setting(handle, asInInterface, 0)` (clean idle baseline).
   - Set sample rate to `44100 Hz` (or negotiated rate from `GET_RANGE`) on `resolvedClockSourceId` (`7`):
     - `bmRequestType = 0x21`, `bRequest = 0x01` (`SET_CUR`), `wValue = 0x0100` (`CS_SAM_FREQ_CONTROL`), `wIndex = (clockId << 8) | acInterface` (`0x0702`), data = `44100` uint32 LE (`44 ac 00 00`).
     - Verify `GET_CUR` sample rate and `CS_CLOCK_VALID_CONTROL` if `clockSourceHasValidityControl`.
   - If `featureUnitId != 0` (FU `2`): ensure unmuted (`SET_CUR` Mute `wValue=0x0100` -> `0x00`, plus per-channel ch 1/2 if needed) and `0 dB` (`SET_CUR` Volume `wValue=0x0201` & `0x0202` -> `0x00 0x00`) — non-fatal if device STALLs optional controls.
   - `libusb_set_interface_alt_setting(handle, asInInterface, activeAltSetting)` (`alt 1`).

2. **Pipelined Async ISO IN Engine (Zero Allocations / Zero JNI in Callback):**
   - Allocate a pool of **8–16 in-flight `libusb_transfer` URBs** (e.g., 12 URBs × 32 HS microframes = 4 ms/URB, 48 ms total pipeline; configurable).
   - Packet size per microframe: `wMaxPacketSize * transactionsPerMicroframe` (`56` bytes for TONEX Plug).
   - Dedicated USB event thread running at high priority (`setpriority(PRIO_PROCESS, 0, -19)` / `THREAD_PRIORITY_URGENT_AUDIO`) executing `libusb_handle_events_timeout_completed(ctx, &tv, &completed)` in a tight loop until stop/disconnect.
   - Inside the static ISO completion callback:
     - **ZERO heap allocations, ZERO mutex locks, ZERO JNI calls, ZERO logging per packet.**
     - Check transfer status (`LIBUSB_TRANSFER_COMPLETED`, `LIBUSB_TRANSFER_NO_DEVICE`, `LIBUSB_TRANSFER_CANCELLED`, error counters).
     - Iterate `iso_packet_desc[i]`: skip packets with `status != LIBUSB_TRANSFER_COMPLETED` or `actual_length == 0` (count packet errors/empty packets atomically).
     - Decode interleaved stereo **MSB-aligned 24-in-32-bit `S32_LE`** (`int32_t` little-endian -> `float = static_cast<float>(sample) / 2147483648.0f`, plus clean support for `S16_LE` / `S24_3LE` so unit tests cover all formats) and push into a **lock-free SPSC ring buffer** (`std::atomic` acquire/release, power-of-two capacity, e.g., ~250 ms–500 ms stereo float32).
     - Track atomic telemetry: `totalFramesCaptured`, `totalPacketsOk`, `totalPacketErrors`, `ringOverruns` (XRUNs), peak/RMS accumulators (or compute RMS on consumer thread).
     - Resubmit URB unless stopping/disconnected; on shutdown/cancel, decrement `inFlightCount` and set `completed = 1` when `inFlightCount == 0`.

3. **Consumer / Audio Delivery & WAV Recording:**
   - Provide a clean native pull API (or Kotlin consumer coroutine polling `nativeReadSamples(sessionHandle, floatBuffer)` + `nativeGetStats(sessionHandle)` every ~20 ms — avoids native->JNI thread attachment overhead and keeps JNI super simple and crash-proof!).
   - Implement a pure Kotlin/C++ **WAV file writer** (`44,100 Hz`, stereo, 16-bit PCM or 24-bit/IEEE float32 WAV — 16-bit PCM or 24-bit PCM is universally playable by Android `MediaPlayer` / `AudioTrack` for the built-in Playback Verification button!).
   - Ensure safe teardown on **Stop** OR **mid-stream USB hot-unplug (`ACTION_USB_DEVICE_DETACHED` / `LIBUSB_TRANSFER_NO_DEVICE`)**:
     - Signal stop flag -> cancel all in-flight URBs -> drain completions via `libusb_handle_events_timeout_completed` with bounded timeout -> join USB thread -> `SET_INTERFACE(asInInterface, 0)` (best-effort) -> release interfaces -> best-effort `libusb_attach_kernel_driver` -> `libusb_close` -> `libusb_exit` -> Kotlin closes `UsbDeviceConnection`.

4. **`:sample-app` Milestone 1 UI Additions:**
   - **Start Capture / Stop Capture** button (auto-requests USB permission if needed; handles live hot-unplug cleanly).
   - **Real-time Stereo L/R RMS & Peak Level Meter** (dBFS bar + numeric readout, ~30–50 Hz UI update).
   - **Live Telemetry Readout:** measured sample rate (frames/sec), total frames, packets OK / errors, ring buffer XRUNs.
   - **Record 10s WAV** (or Start/Stop WAV recording) saved to app storage + **Play Last WAV** button (`MediaPlayer` / `AudioTrack`) + **Share WAV** via `FileProvider` so recorded guitar tone can be verified both on the phone and on PC!

5. **Unit Tests & Build Hygiene:**
   - Add pure C++17 host `ctest` unit tests for:
     - Lock-free SPSC ring buffer (wrap-around, full/empty, overrun accounting, concurrent producer/consumer stress test).
     - PCM decoders (`S32_LE` 24-in-32 MSB-aligned matching TONEX Plug Frame 3501 spec, `S24_3LE`, `S16_LE`, partial/unaligned byte-length safety).
     - WAV header generation (exact RIFF/fmt/data chunk byte verification).
   - Keep `libuac2_driver.so` dynamic exports strictly limited to `Java_com_tonex_uac2_*` (`-Wl,--exclude-libs,ALL`), 16 KB ELF alignment (`0x4000`), and Windows `--driver-mode=g++` intact.

---

### 3. Hardware Verification Criteria (Milestone 1 Sign-Off on `SM-S918B`)

1. Host `ctest` + `./gradlew :uac2-driver:testDebugUnitTest :uac2-driver:assembleDebug :sample-app:assembleDebug` pass with 0 warnings/errors and 16 KB alignment intact.
2. On S23 Ultra (`SM-S918B`) with TONEX Plug (`1963:00d5`):
   - Live stereo L/R meter responds cleanly to guitar playing with ~44,100 frames/s throughput and `0` XRUNs.
   - Recorded 10-second `.wav` plays back clean audible guitar tone (no crackles, no dropouts, exact pitch/speed at 44.1 kHz).
   - Unplugging the TONEX Plug mid-capture stops gracefully with `0` SIGSEGV / ANR / FD leaks, and replugging allows starting a new capture immediately.

Start by presenting a brief Milestone 1 technical design (native classes, SPSC ring sizing, URB pipeline parameters, JNI pull API, and `:sample-app` controls) and then implement and verify it!
```
